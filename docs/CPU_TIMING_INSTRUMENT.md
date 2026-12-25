# CPU timing instrument

A diagnostic model of where a VR4300 spends its cycles, built into the pure
interpreter by `CPU_TIMING_INSTRUMENT=1`. It answers one question: how far does
the real cost per instruction move, within a title, from the flat
`count_per_op` charge the core uses? It is a measuring tool. No shipping build
defines the flag.

It has two parts. The **cost model** (`r4300/cpu_time_model.c`) is in every
build: given an instruction and the register and TLB state the engine is about
to use, it says how many cycles the instruction takes, and keeps its own cache
tags, write buffer and clock. The **instrument** (`r4300/cpu_timing_instrument.c`,
only with the flag) books what the model charges into windows and writes them
out.

The instrument only observes. With the flag on and the
[CPU time switch](#driving-count-the-cpu-time-switch) off, the model writes no
emulator state: emulated Count, interrupts and memory are the same with the
flag off and on; `emu.unit.cpu_timing_count_parity` runs one workload on both
builds and on all three engines and requires identical traces. Without the
flag and with the switch off, nothing reports to the model: the interpreter
tests one flag per instruction and per exception.

With the switch off the model does not drive Count, so a timing test ROM
cannot pass or fail on it. The hardware numbers it restates are checked
against its own cycle counts in `emu.unit.cpu_timing_model` instead.

## What is modelled

Evidence classes: **hw** — measured on a console by a public test;
**doc** — stated by the manufacturer's documentation; **model** — taken from
another emulator's model, not independently measured; **inferred** — derived
here, reasoning given.

Sources:

- *systemtest*: [n64-systemtest](https://github.com/lemmy-64/n64-systemtest)
  timing build, `src/tests/timing/mod.rs` and `cache.rs`; the same rows are in
  [`tools/conformance/expectations/systemtest.timing.json`](../tools/conformance/expectations/systemtest.timing.json).
- *systembench*: [n64-systembench](https://github.com/rasky/n64-systembench)
  `src/main.c`, expected console results.
- *accu64*: [Accu64](https://github.com/rcombs/Accu64), revision `213c6c3b`:
  bounds and observations from an original NTSC console, by test number. Its
  figures are for a whole window in Count or PClock; those here are per access.
- *manual*: NEC, *VR4300, VR4305, VR4310 User's Manual*, document U10504EJ7V0UM00.
- *n64brew*: the [VR4300 page](https://n64brew.dev/wiki/VR4300) of the N64brew wiki.
- *ares*: [ares](https://github.com/ares-emulator/ares) `ares/n64/cpu`, read for
  its constants only; no code is taken from it.

### Caches

| Property | Value | Evidence |
|---|---|---|
| Instruction cache | 16 KiB, direct mapped, 32-byte lines (512), index = virtual address bits 13:5 | doc: manual 11.2.1 |
| Data cache | 8 KiB, direct mapped, 16-byte lines (512), index = virtual address bits 12:4, write-back | doc: manual 11.2.2 and 11.3.1; hw: systemtest "Data cache Size" |
| Tag | physical address bits 31:12 plus a valid bit; the data cache adds a dirty bit | doc: manual 11.2.1, 11.2.2 and 5.4.8 |
| kseg0 | cached unless Config.K0 = 2 | doc: manual 5.4.6 |
| kseg1 | never cached | doc: manual 5.2.4 |
| Mapped pages | cached unless EntryLo.C = 2 | doc: manual 5.4.3 |
| State at start | every line invalid | inferred: a saved state carries no cache contents, so the first window is discarded |

Only tags are kept. Cache *contents* are not modelled, so stale data after a
missing flush cannot be reproduced; that is outside the question asked.

`CACHE` operations update the tags as documented (manual 4.6.8 and the `CACHE`
entry of chapter 16): Index_Invalidate, Index_Load_Tag, Index_Store_Tag
(from TagLo), Hit_Invalidate, Fill and Hit_Write_Back for the instruction
cache; Index_Write_Back_Invalidate, Index_Load_Tag, Index_Store_Tag,
Create_Dirty_Exclusive, Hit_Invalidate, Hit_Write_Back_Invalidate and
Hit_Write_Back for the data cache. A write-back of a dirty line goes to the
write buffer.

### Cycle costs

One PClock per instruction, plus:

| Stall | Extra PClock | Evidence |
|---|---:|---|
| Data cache miss (line fill) | 40 | hw: systemtest "Load Miss", median 41 to 42 total, average 42.5 to 43.3, accepted range 38 to 103; accu64 #781 to #793, 41 alone or on another RDRAM page than the last access, 34 on the same page |
| Instruction cache miss (line fill) | 48 | model: ares; inside the console's range. hw: accu64, 42 to 46 for one line (#39), 43 to 45 for 32 in a row (#936), about 51 where two lines on different pages evict each other (#1513) |
| Dirty line replaced or written back | 0 for the pipeline; the line occupies the bus for 34 | doc: manual 4.9 and 11.3.2, the line moves to the write buffer and the pipeline continues. Bus time: hw, accu64 #912, 64 misses in a row take 32 to 33 longer each over a dirty line |
| Uncached RDRAM read | 31; 34 for a doubleword | hw: systemtest "Load from uncached", median 32 total; systembench 34 and 37 against 3 cached |
| RCP register read | 21 | hw: systembench, 24 against 3 |
| Cartridge (PI bus) read | 216 | hw: systembench, 144 RCP cycles |
| PIF (SI) read | 2961 | hw: systembench, 1974 RCP cycles |
| Uncached store | 0 while one of four write-buffer entries is free | hw: systemtest "4 element write-buffer for uncached memory"; doc: manual 4.9 |
| Buffered store on the bus | 15 each, in order | hw: accu64 #930, 64 uncached word stores in a row take 832 to 888 longer than cached ones. Measured on one RDRAM page; used for every address and size |
| Write buffer full | wait for the oldest entry | doc: manual 4.9 |
| Read or line fill with writes pending | wait for all of them | doc: manual 4.9 |
| Instruction micro-TLB miss (two entries, least recently used replaced) | 3 | doc: manual 4.6.2 |
| Load followed by a use of its target | 1 | hw: systemtest "CPU register dependency"; doc: manual 4.6.5, n64brew |
| Store followed by a data-cache access | 1 | doc: manual 4.6.7. Not measured by a console test |
| MULT, MULTU | 4 | hw: systemtest "Individual instructions (CPU)"; doc: manual Table 3-12 |
| DMULT, DMULTU | 7 | as above |
| DIV, DIVU | 36 | as above |
| DDIV, DDIVU | 68 | as above |
| MTC0, DMTC0 | 1 | hw: systemtest "Individual instructions (CPU)" |
| CACHE | 5 | hw for Index_Load_Tag on the data cache (systemtest); inferred for the other operations |
| ADD, SUB (S, D) | 2 | hw: systemtest "COP1 instruction"; doc: manual Table 7-14 |
| MUL.S / MUL.D | 4 / 7 | as above |
| DIV, SQRT (S / D) | 28 / 57 | as above |
| ROUND, TRUNC, CEIL, FLOOR, CVT.W, CVT.L, CVT from W or L | 4 | as above |
| CVT.S from D | 1 | as above |
| CVT.D from S, MOV, ABS, NEG, compares | 0 | as above |
| A multi-cycle operation on zero, infinity, NaN or a denormal; MUL by a power of two; SQRT of a negative; CVT of integer zero | 1 instead of the full latency | hw: systemtest "COP1 instruction" |
| Use of the previous instruction's floating-point result | 1 | hw: systemtest "COP1 register dependency" |
| Not-taken likely branch | 1, for the nullified delay slot | hw: systemtest "Likely branch has to count the skipped instruction" |
| Taken branch or jump | 0 | hw: systemtest "Individual instructions (CPU)" |
| SYSCALL, BREAK exception entry | 4 | hw: systemtest "Exceptions" |
| Other exception entry | 5 | hw: systemtest "Exceptions" |
| Interrupt entry | 5 | inferred: same pipeline flush as the other exceptions |

The load interlock follows the measured rule, which is wider than "uses the
loaded value": the previous load's target is compared with the `rs` and `rt`
*fields* of the next instruction whether or not it reads them. J and JAL are
exempt; floating-point moves compare `rt` only; floating-point loads and
stores compare the base only. MFC0 and DMFC0 behave as loads. A load into r0
never interlocks.

### Not modelled

- Bus contention with the RCP. The costs above are those of an idle bus. On a
  console 64 dependent uncached loads take longer by this much each, in PClock
  (accu64, #948 to #991): during RSP DMA from RDRAM 25 to 33 and to RDRAM 27 to
  34, against 32 on an idle bus; during an RDP fill 16 to 23; with VI scanout
  -1 to 1; with AI or PI DMA -3 to 3.
- RDRAM pages. An access to another page than the last costs 6 to 10 more
  (accu64 #789 to #793 and #942). The data cache fill above is the dearer case and the
  uncached read the cheaper one.
- RDRAM refresh, which the averages above include and the medians do not.
- The load interlock's one cycle is not spent after a load that missed
  (accu64 #795); the model charges it.
- Half-cycle effects and the exact phase of interrupts.
- GoldenEye's `0x7F000000` code block: the core serves it straight from the
  cartridge, so the game's own TLB-miss handler, which pages that code in on a
  console, does not run and is not counted.
- Idle loops the interpreter skips. Their Count is reported separately
  (`idle_count`) and is not part of the cost per instruction.

## Driving Count: the CPU time switch

The core option `parallel-n64-accurate-timing` turns the switch on with the
build's values. The environment variable `PARALLEL_N64_CPU_TIME`, read when
content loads, turns it on alone or names other values. With it on, the cost
model drives COP0 Count in place of the flat `count_per_op` charge and the per-cartridge table behind it: Count is half
the PClock the model has charged, rounded down, wherever the core brings
Count up to date (a read of Count, a branch's end, an exception, a
savestate). COP0 Random goes down by one for each instruction executed, as it
does without the switch, whatever the instruction costs. Nothing else about
time changes: the event queue, the master clock and every device still run
from Count.

| Setting | Meaning |
|---|---|
| unset, empty or `0` | off; the core charges as it always has. With the option, the same as `1` |
| `1` | on, with the build's parameter values |
| a comma-separated list | on; each item is a table name, which sets every parameter, or `name=value` for one; items apply in order over the build's values |

The tables are `nominal` (the costs above), `low` (`icache_fill=46`,
`dcache_fill=38`, `line_drain=0`, `uncached_write_drain=0`, `store_busy=0`)
and `high` (`icache_fill=52`, `dcache_fill=42`, `writeback_stall=40`): the
ends of the range the [decision rule](#decision-rule) names. `high` here means
what its text says, a dirty line's write-back stalling the pipeline behind
whatever is buffered; `analyze.py` approximates that after the fact from a
nominal run's counts, so the two `high` figures are not the same number.

The build's values are the nominal table with the make variable
`CPU_TIME_COSTS` applied, which takes the same list
(`make CPU_TIME_COSTS=high`, `make CPU_TIME_COSTS=icache_fill=46,store_busy=0`).
It changes nothing while the switch is off.

With the option the line starts `Accurate timing (core option): CPU time`
instead of the switch's name, unless the variable names values.

A setting the core cannot read leaves the switch off and logs an error; it
never runs with values other than the ones it logs.

Every parameter is a number of PClock:

| Parameter | Nominal | Row above |
|---|---:|---|
| `base` | 1 | every executed instruction |
| `nullified` | 1 | not-taken likely branch |
| `icache_fill` | 48 | instruction cache miss |
| `itlb_miss` | 3 | instruction micro-TLB miss |
| `dcache_fill` | 40 | data cache miss |
| `line_drain` | 34 | bus time of a dirty line in the write buffer |
| `writeback_stall` | 0 | nonzero: a dirty line's write-back stalls the pipeline this long instead of being buffered |
| `uncached_rdram`, `uncached_rdram64` | 31, 34 | uncached RDRAM read, word and doubleword |
| `uncached_rcp`, `uncached_pi`, `uncached_si` | 21, 216, 2961 | RCP register, cartridge and PIF reads |
| `uncached_write_drain` | 15 | buffered store on the bus |
| `icache_fill_open`, `dcache_fill_open`, `line_drain_open` | 44, 34, 27 | the same three without a page change, used while a bus model is attached (below) |
| `load_interlock`, `store_busy`, `fpu_interlock` | 1, 1, 1 | the three one-cycle interlocks |
| `mult`, `dmult`, `div`, `ddiv` | 4, 7, 36, 68 | multiply and divide |
| `mtc0`, `cache_op` | 1, 5 | MTC0 and DMTC0; CACHE |
| `fpu_add`, `fpu_mul_s`, `fpu_mul_d`, `fpu_div_s`, `fpu_div_d` | 2, 4, 7, 28, 57 | COP1 arithmetic; the divide costs are SQRT's too |
| `fpu_convert`, `fpu_cvt_s_d`, `fpu_trivial` | 4, 1, 1 | conversions; CVT.S from D; a multi-cycle operation that ends early |
| `exception_syscall`, `exception_other`, `exception_interrupt` | 4, 5, 5 | exception entry |

**The bus.** `cpu_time_bus_wait` (`cpu_time_model.h`) is where a model of the
RDRAM bus attaches: pages, refresh and the RCP's traffic. While it is set,
the cost model charges an RDRAM access what it takes in an open page and adds
what the function answers. It is called once for each access, with the kind,
the address, the size and the machine time the access gets the bus.
`ri/rdram_bus.c` is that model (docs/RDP_TIME.md, "The CPU on the bus"). It is
attached at power-on if the RSP time slice and the VI's and the RDP's device time
are on, and the log then says `CPU time: waits for the RDRAM bus on.`;
`PARALLEL_N64_CPU_BUS=0` leaves it out. Without it the costs are the ones in the
table. `line_drain_open` is an estimate. The `low` and `high`
tables leave the three `_open` costs alone.

**The cold boot.** The core powers on with the RDRAM set up, as after a reset,
so the part of IPL3 that sets it up never runs. On a console it does, uncached
from DMEM, after IPL3 has set Count to zero. `ri/ri_controller.c` charges its
time when IPL3 reads `RI_SELECT` to decide: 4.49 million PClock and 1.83 million
for each 2 MB module, 87 ms with 4 MB and 126 ms with 8 MB. The numbers are the
instructions of the retail 6102 boot code run on a model of the modules, at the
costs above (about 21 PClock of each instruction are its fetch, for which the
RCP register read stands in). They depend on one property of a module, the
manual current value from which it answers without errors. 21 of 63 is assumed:
half of the 40 mA swing at 0.95 mA a step (n64brew, *RDRAM*, "Current Control
calibration"). From 11 to 26 the result is 70 to 96 ms with 4 MB, 91 to 144 ms
with 8 MB. No console measurement of it is known, nor one of what an instruction
fetched from DMEM costs. The only outside figure points to more: libdragon's
authors give Nintendo's IPL3 nearly 500 ms cold and under 300 ms warm
(`boot/README.md`), about 200 ms apart. A lower bound comes from BattleTanx, which
sets a timer before its timer list exists if less than 500 ms have passed when it
looks for controllers: without the charge that is 436 ms after Count's start, so
the set-up takes at least 64 ms if the rest of the start-up is right. Boot code
other than Nintendo's that reads `RI_SELECT` is charged the same time. Games see
it as Count; the fields that end meanwhile reach the frontend as one.

**Engines.** The pure interpreter reports every instruction to the model
before running it. The block JIT works out what an instruction's
word and its neighbours decide when it compiles a block (base cycles, the
interlocks between two known instructions, multiply and divide, floating
point), and tests the rest inline: the instruction-cache line at a line's
first instruction, the data-cache tag at a load or store, the operands a
floating-point shortcut depends on. A test that fails calls the model. Code
in uncached memory and instrumented builds make the interpreter's reports
instead. Count, the interrupts and the model's saved state are the
interpreter's wherever the program can see them; `emu.unit.cpu_time_fuzz_*`
compares the two on generated programs. `PARALLEL_N64_BJIT_INLINE=0x3FFF`
switches the inline costs off for a comparison. The cached interpreter and
AArch64's `new_dynarec` do not report. With the switch on the core therefore runs the
pure interpreter if that is the engine asked for, and otherwise the block JIT
(without a host backend it runs its blocks through the interpreter, which
reports, so there the option leaves the switch off).

**Log.** At content load: `CPU time (development switch): model on, parameters
<digest>: base=1 nullified=1 …`, every value in use and a 32-bit digest of
them, or the error for a setting that was refused. When the machine starts:
`CPU time: model; R4300Emulator <mode>, CountPerOp <n> ignored.` When it
stops: `CPU time: <n> instructions, <n> nullified slots, <n> PClock (<cpi>
per charged instruction), <n> PClock idle.` A run that is meant to use the
model should assert the first line and its digest.

**Savestates.** The model's state is the optional `PRCT` chunk
([SAVESTATE_FORMAT.md](SAVESTATE_FORMAT.md)), written only with the switch on.
A state without it loads with every cache line invalid.

**What the switch does not do.** Idle loops the interpreter skips still move
Count straight to the next event. Where an event is ordered "one instruction
past now" (the next Compare match) the distance is one Count tick. The RSP and
the devices keep their own time rules.

## Output

Set `PARALLEISH_CPU_TIMING_OUT` to a file. The instrument writes JSON Lines:
a header (format `paralleish-cpu-timing/1`, `count_per_op`, `drives_count`
(whether the switch was on), cache geometry and every parameter value), then
one record per window of
`PARALLEISH_CPU_TIMING_WINDOW_VIS` vertical interrupts (default 60). The last,
partial window is written with `"complete": false` when the core unloads.

Each window has:

- `instructions`, `nullified`, `pclock`, and the emulated `count_delta` and
  `idle_count` over the same span, for comparison with the flat charge;
- `buckets`: PClock by cause (base, each stall above); they sum to `pclock`;
- `events`: counts of cache lookups and misses, uncached accesses by bus,
  interlocks, write-buffer waits, exceptions;
- `classes`: per instruction class (ALU, branch, load, store, multiply,
  divide, four floating-point groups, CP0, CACHE, trap), the instruction count
  and the PClock spent executing them, fetch stalls excluded;
- `block_cpi_hist`: a histogram of the cost per instruction of consecutive
  4096-instruction blocks, in steps of 0.125 from 1.0, for the distribution
  inside the window.

Only the pure interpreter records. The other engines run unchanged, except
that with the CPU time switch on the block JIT reports to the model too, and
an instrumented build then records its instructions as well.

## Analysis

[`tools/cpu_timing/analyze.py`](../tools/cpu_timing/analyze.py) reads one file
per scene:

```sh
python3 tools/cpu_timing/analyze.py oot=out/oot.jsonl sm64=out/sm64.jsonl \
  --json out/summary.json > out/summary.md
```

Scenes of the same title share the part before `/`
(`oot/forest=…  oot/field=…`) and are judged together. It prints, per scene,
the cost per instruction (CPI) overall, per window and per 600-VI stretch, the
block distribution, cache miss rates, the share of each stall and the per-class
costs, and beside them the flat charge: `count_per_op` Count is
`2 × count_per_op` PClock per charged instruction, and the fixed-point charge
that would match the measurement is `CPI / 2 × 256` in 1/256ths of a Count. A
charged instruction is an executed one or a nullified delay slot, which the
core also charges.

## Decision rule

Fixed before any scene was measured. The constants are at the top of
`analyze.py`; changing one after seeing data invalidates the decision.

1. **Data.** Per scene, windows of 60 VIs. Window 0 is discarded (caches start
   empty). At least two whole 600-VI stretches must follow; a partial stretch
   at the end is dropped.
2. **Reference.** For each title, `CPI_t` = total PClock ÷ total charged
   instructions over all retained windows of all its scenes. This is the flat
   charge that would be chosen for the title.
3. **Deviation.** For a span of windows, `|CPI_span ÷ CPI_t − 1|`. For each
   title, `D_t` is the larger of
   - the largest deviation of any 600-VI stretch, and
   - the 95th percentile (nearest rank) of the 60-VI window deviations.
4. **Class**, for one table of cost constants:
   - **flat** if `D_t ≤ 0.10` for every title;
   - **prototype** if `D_t > 0.25` for any title;
   - **between** otherwise.
5. **Sensitivity.** The class is computed three times: with the constants
   above (*nominal*), with *low* costs (instruction fill 46, data fill 38,
   no write-buffer waits, no store-busy cycle) and with *high* costs
   (instruction fill 52, data fill 42, every dirty-line write-back stalling
   the pipeline for its 40 PClock). If the three disagree, the decision is
   **between**: a result that depends on an unmeasured constant is not allowed
   to choose either end.
6. **Outcome.** *flat*: keep a flat charge, make it fixed-point, regenerate the
   per-title table from `CPI_t`. *prototype*: prototype tag-only cache timing in
   all three engines, adopted only at no more than 3% median and 5% worst-case
   loss of 1× speed on the benchmark scenes. *between*: flat charge now,
   revisit with RSP timing.

Differences *between* titles do not count as deviation: a flat charge is
per title already.

Read the result with two limits in mind. The benchmark scenes are stationary
anchors, one per title, run without input, so they bound the variation inside
one scene and say nothing about variation across the scenes of a title; add
scenes of the same title to measure that. And a low deviation in the
instrument does not show the flat charge is *right*, only that it is steady.

## Running it on game scenes

Build an instrumented core from a clean tree, and clean again afterwards so
that no later build links instrumented objects:

```sh
make clean
nice -n 19 make -j4 CPU_TIMING_INSTRUMENT=1
cp paralleish_libretro.so /path/to/instrumented/
make clean
```

Run each scene once on the pure interpreter with the
[throughput benchmark runner](../tools/benchmark/), which resolves the pinned
ROM and state, confirms the engine and the state load in the log, and holds
the host's RetroArch lock. One invocation per scene, so that each has its own
output file; the runner's 16-frame processes overwrite the file first and the
long process, which runs last, leaves the one that is analysed:

```sh
for scene in oot mm sm64 mk64 bk conker pm goldeneye pd; do
  PARALLEISH_CPU_TIMING_OUT="$OUT/$scene.jsonl" \
  python3 tools/benchmark/run_benchmark.py \
    --core /path/to/instrumented/paralleish_libretro.so \
    --retroarch-bin /path/to/retroarch --base-config /path/to/base.cfg \
    --manifest /path/to/scenes.json --rom-map /path/to/rom-map.json --blobs /path/to/blobs \
    --engines pure_interpreter --scales 1x --repetitions 1 \
    --short-frames 16 --long-frames 3690 --timeout 3600 \
    --scenes "$scene" --vulkan-icd /path/to/icd.json --out "$OUT/run-$scene"
done
```

3690 frames give the discarded window, sixty 60-VI windows (six 600-VI
stretches) and half a window of slack. `analyze.py` refuses a file with fewer
than 21 complete windows, so the output of a 16-frame process cannot be
analysed by mistake. The frame rates the runner reports are meaningless here.
