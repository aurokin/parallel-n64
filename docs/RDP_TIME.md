# RDP time

> **Not in a release.** This branch changes these prices of the model: what a CPU
> access to an open row costs the drawing, how long a CPU access holds drawing
> with depth up, the lines of a triangle above the scissor, a line with depth and
> no colour read, and pixels that fail the depth test. With them the slow scenes we
> compared with a console come close to it, but the fast ones run further ahead of
> it than before. Something else takes too little time there, and it is not known
> what. The tables below say of each price whether it is measured, inferred or a
> **guess**; for the fixed part of a line in 2-cycle mode no console figure was found.

How long the RDP takes to finish a command list, as the machine sees it. The
model is `mupen64plus-core/src/rdp/rdp_time.h`; the decision is
[ADR-0028](adr/0028-one-machine-two-outputs.md) decision 5 and its amendment
of 2026-12-22.

Commands still take effect when `DPC_END` is written
([ADR-0027](adr/0027-rdp-effects-at-acceptance.md)). The model adds up what the
accepted commands cost and delays two things until that time has passed: the DP
interrupt of a Sync Full, and the busy bits of `DPC_STATUS`. `DPC_BUFBUSY`,
`DPC_PIPEBUSY` and `DPC_TMEM_BUSY` count the same time. The cost is integer
arithmetic on the command words. Host and GPU time are never inputs.

A title held to one video field per graphics task (ADR-0026, 2026-12-22) keeps
that floor: its interrupt comes at the later of the two times.

Donkey Kong 64, the only such title, needs the floor with this model too. With
RDP, RSP, PI and VI time the shortest update of its opening story takes 12.0 ms
of a 16.7 ms field. An update that starts in the first 4.7 ms after a VI
therefore ends before the next one, and the game then divides by zero fields.
Runs without the floor pass when no short update starts in that window. Three
start phases passed that way, so passing runs do not show that the floor can go.
It can go when the shortest update is longer than a field.

It is on with the core option `parallel-n64-accurate-timing`, and by itself with
`PARALLEL_N64_DEVICE_TIME=dp`, which needs neither the RSP time slice nor PI
time. Off, a Sync Full is immediate, as before.

## Constants

Cycles are RCP cycles, 62.5 MHz. The columns say how close each constant is to
a measurement on a console.

| Cost | Value | Basis |
|------|-------|-------|
| 16-bit pixel, 1-cycle and 2-cycle mode, by colour read, depth compare, depth update, and whether the colour and the depth image share an RDRAM bank | 1.05 to 4.76 cycles, 32 entries, less a line's cost over 320 pixels | **Measured.** The average times with the VI off of [RDP-Timing-Tests](https://github.com/Thar0/RDP-Timing-Tests) for a 320x240 rectangle, less a cycle a line. The unit test holds the model to them within 0.5% |
| A line of a primitive | 14 cycles, 8 more with colour read, 25 with depth compare, 27 with depth update; 52 with depth compared and updated and no colour read | The parts are **fitted** to 22 console timings in Accu64, below. The 52 is **measured**, by the rectangles of [sm64-lightning](https://github.com/lulebo/sm64-lightning)'s lab ROM; the parts would add up to 66. The same in 2-cycle mode and for 32-bit images is a **guess**: all of them are in 1-cycle mode at 16 bits |
| A pixel that fails the depth test | with colour read 0.59 (1-cycle) and 0.71 (2-cycle) of one that is compared and updated, without it 0.48 (1-cycle) | **Measured** by sm64-lightning's lab ROM, each image in a bank of its own. **Guesses**: 2-cycle mode without colour read, 2.05 cycles, as a pixel without depth; and with both images in one bank the same share, or without colour read the same time |
| A line of which every pixel fails | 44 cycles with colour read, otherwise as a drawn one | **Measured** there in 1-cycle mode. In 2-cycle mode a **guess** |
| A primitive in atomic mode | 35 cycles after its last span | Programming Manual 12.2: 30 to 40 null cycles. The middle is a **guess**; not measured |
| Sync Pipe, Sync Tile, Sync Load | 50, 33, 25 cycles | n64brew, RDP commands, which gives them as measured |
| Any other command | 1 cycle | n64brew, RDP commands |
| Triangle and rectangle commands | 1 cycle per 64-bit word | **Inferred** from the width of the command bus. No measurement of edge setup was found |
| Reading a triangle's words from RDRAM | the bus time of that read, times 0.05 to 1.09 by mode: 26 cycles for a shaded, textured one with depth compared, updated and colour read | **Derived**: the bus time is the data sheet's, the figure is what the RSP's DMA costs the drawing, and that the RDP's own read costs the same is **inferred**. sm64-lightning's notes (revision e1e6ebfb, HWCAL_XBUS) have about 40 cycles from a model, and no console figure. Nothing over the XBUS, as in Diddy Kong Racing. It is 0.7 to 1.9% of the drawing time and makes a picture up to 0.9% longer, so it is not what the fast scenes miss |
| A line of a triangle above the scissor | 8.6 cycles | **Fitted** to an NTSC console by [sm64-lightning](https://github.com/lulebo/sm64-lightning) (revision e1e6ebfb, `docs/optimization-notes.md`, rounds 47 and 48), from real frames cut into sections. Without those lines the console drew 24 frames 2.8% faster, and 12.4% in the scene with most of them. The RDP steps down the edges from the triangle's top. The notes give no frame's time in cycles, so the price cannot be worked out again from that. n64brew (RDP commands, Set Scissor) has **one cycle** for such a line and names no measurement; the two disagree, and no other timing was found. Below the scissor it stops, by the same notes. What lies beside the scissor costs nothing here, although **a cost is documented**: the reference page of gSPClipRatio and the Programming Manual (11.6, Clipping and Culling) say that the RDP spends time on parts it scissors away, without a number, and n64brew says that it spends none. Its size is **not known**. That these lines do not wait for the bus is **inferred**: they move no data |
| 32-bit colour image | 0.84 cycles more per colour access of a pixel | **Inferred**: the colour read costs that much per 16 bits in the timing tests |
| Fill and Copy | 184.9 cycles for a line of 320 16-bit pixels: 2.21 a doubleword touched and 1.52 a transaction of up to 16 | **Measured** for that line, by [Accu64](https://github.com/rcombs/Accu64) test 386. The split between the two is **inferred**, and so is Copy, which writes the same way |
| Load Block | 40.4 cycles and 3.354 a doubleword | **Measured**: a line through Accu64's 128, 512 and 2,048 bytes (tests 1100, 1128), which it meets within 1% |
| Load Tile | as Load Block, and 3.04 cycles for each line after the first | The rate is **inferred** from Load Block, the line is **derived** below |
| The RSP's DMA while the RDP draws | the DMA's own bus time, times 0.05 to 1.09 by mode; Fill, Copy and loads times 1 | **Measured** for two modes in Accu64 test 1162, the others **derived** from the timing tests with the VI on and off, below |
| The VI's reads while the RDP draws | their bus time, times 0.05 to 1.80 by mode and shared banks; Fill, Copy and loads times 1 | How much it reads is **measured** by Accu64, but for conditional anti-aliasing, below. What that costs the drawing: as for the RSP |
| Load TLUT | 1 cycle an entry | **Inferred**: an entry fills one 64-bit TMEM word |

A bank is a megabyte.

## Fill, Copy and loads

These move 64 bits a cycle over the RDRAM bus at best (Programming Manual 12.1,
n64brew). A console is far from that. Accu64 (revision 213c6c3b), a test ROM
whose figures were taken on NTSC consoles, times lists of fills and loads from
the write of `DPC_END` to the DP interrupt. In Count, of which a cycle has 0.75:

| List | Console | Model |
|------|---------|-------|
| Eight fills of 320x240, less eight of 320x60 | 198,854 to 200,494 | 199,568 |
| 16 loads of 128 bytes, less 16 Load Syncs | 711 to 976 | 829 |
| 16 loads of 512 bytes, less 16 Load Syncs | 2,638 to 3,001 | 2,762 |
| 16 loads of 2,048 bytes, less 16 Load Syncs | 10,344 to 11,017 | 10,493 |

The RDRAM itself needs about half of that for a fill and a third for a load:
the data sheet of the console's type (OKI MSM5718B70) gives 4 + 2 clocks of a
quarter cycle around the data of a write and 10 + 2 around a read, for each
transaction of at most 128 bytes (n64brew, RDRAM interface), up to 30 for
another row of 2 KB, and the boot code spends 52 cycles in each 3,972 on
refresh. What the RDP does with the rest is not known.

Both tests ran with the picture off. By another the rate of a load is 3.2 cycles
a doubleword with the picture off and 3.7 with it on; the model has 3.35 and,
with the VI's reads below, 3.79.

`DPC_TMEM_BUSY` counts a load's time without the fixed part: 3.2 to 3.4 cycles
a doubleword in the same tests.

## Narrow lines

The rectangle tests are 320 pixels wide. Accu64 has lists of narrow triangles,
and there a line costs far more than its pixels at the full-width rate. Before
2026-12-23 the model widened each line to groups of 8 pixels and charged one
cycle for it, which came to 5% to 46% less than the console on every list here.
Cycles a line, tapers from the width given to nothing:

| Lines | Console | Model |
|-------|---------|-------|
| 192 pixels, plain | 125 | 111 |
| 192, colour read | 240 | 221 |
| 96, plain | 77 | 63 |
| 96, colour read | 141 | 122 |
| 128, compare | 196 | 199 |
| 128, compare and read | 263 | 259 |
| Zero width, compare and read | 52 | 50 |
| Zero width, read | 24 | 24 |
| 16, compare and read | 79 | 75 |
| 64, compare, update and read | 222 | 219 |
| 64, compare and update | 166 | 163 |
| 24 on every line, compare, update and read | 184 | 181 |
| 48 on every line, compare, update and read | 291 | 288 |
| 20 on every line, compare, update and read, each image in its own bank, a picture on the screen | 166 | 160 to 179 |

One rate and one line cost by mode cannot meet them all: a 32nd pixel can cost
as much as ten others, and where a line starts in its 64 bytes changes its cost
by about 25 cycles (Accu64's TEW5 and FSL1). Which rule does that is not known,
so the model stays with the straight line. All but the last list ran with the
picture off, as did the rectangles the pixel rates come from. For the last the
model depends on the bank the picture is in, which the test does not say.

Where a line lies in its 64 bytes was timed for one mode, and not used for the
fit: textured, 1-cycle, colour read, atomic, no depth, picture off (Accu64's
R0E4 and R0E7, revision 9eca3f96). The colour image moves by 8 bytes at a time,
the draw stays the same. Cycles a line, with the primitive's own share:

| Lines | Console, 8 places | Their mean | Model |
|-------|-------------------|------------|-------|
| 96 pixels on each of 24 | 206 to 228 | 219 | 222 |
| 108 pixels, 4 less each of 27 | 134 to 158 | 145 | 139 |

The place alone changes a line by up to 24 cycles, and not in the same way for
both shapes. The model knows no places; it is within 1% and 4% of the means.

## Line and triangle prices by mode

What each price of a 16-bit picture rests on, with every console figure found so far
(2026-12-25). A triangle costs its command words, one a cycle (**inferred**), and its
lines; a line costs a fixed part and its pixels. RCP cycles; `con` is a console, `mod`
the model. Lists of lines are Accu64's, above, as cycles a line. "Rectangle" is
sm64-lightning's lab ROM (revision e1e6ebf, docs/optimization-notes.md): the fixed part,
from 1,000 rectangles of 32x4 against 4x32 pixels, and a triangle of 12x12.

| Mode | Depth | Colour read | A pixel at full width, con / mod | Fixed part, mod | Console figures for narrow lines, con / mod | Status of the fixed part |
|---|---|---|---|---|---|---|
| 1-cycle | none | no | 1.05 / 1.05 | 14 | lists 125 / 111 and 77 / 63; rectangle 14 / 14 | **Measured**, and the sources differ: 14 too cheap by the lists, right by the rectangle |
| 1-cycle | none | yes | 2.12 / 2.13 | 22 | lists 240 / 221, 141 / 122, 24 / 24, 219 / 222, 145 / 139 | **Measured**: up to 19 too cheap, by width |
| 1-cycle | compared | no | - / 2.28 | 39 | list 196 / 199 | **Measured** |
| 1-cycle | compared | yes | - / 3.03 | 47 | lists 263 / 259, 52 / 50, 79 / 75 | **Measured** |
| 1-cycle | compared and updated | no | 2.86 / 2.94 | 52 | list 166 / 163; rectangle 52 / 52; triangle 808 / 847 | **Measured**: the rectangle's figure. The sum of the parts, 66, was 10 to 14 too dear by both sources |
| 1-cycle | compared and updated | yes | 3.64 / 3.66 | 74 | lists 222 / 219, 184 / 181, 291 / 288; rectangle 72 / 74; triangle 1,105 / 1,161 | **Measured** |
| 1-cycle | updated only | either | - | 41, 49 | none | **Inferred**: the sum of the parts |
| 2-cycle | none | no | 2.06 / 2.05 | 14 | none | **Guess**: as in 1-cycle mode |
| 2-cycle | compared and updated | yes | 3.41 / 3.62 | 74 | none | **Guess**: as in 1-cycle mode |
| 2-cycle | the others | either | - | as in 1-cycle mode | none | **Guess**: as in 1-cycle mode |

The pixels at full width are **measured** in all these modes, 2-cycle too, by
RDP-Timing-Tests; the column has sm64-lightning's figures, a second source, where it
gives one. Its images were in banks of their own. sm64-lightning's source times lines
in 2-cycle mode too, but its notes do not give the result.

For lines in 2-cycle mode there is only a price **fitted by others, not measured**.
The author of those notes has an emulator whose RDP model is fitted to the same
console tests, within 5.8% on average
([cen64 fork](https://github.com/lulebo/cen64), revision 5863bcd90, `PROFILING.md`,
"Calibration"). The rectangles, put through that model, give a fixed part of 14.5
cycles without depth, 54.0 with depth compared and updated and 73.2 with the colour
read too in 1-cycle mode, and 14.6, 56.4 and 75.5 in 2-cycle mode. It has one line
price for both modes, so a difference between them would only show as a worse fit, and
the error of each test is not published.

Only the line with depth and no colour read was changed for this table. Two things keep
it from being a correction of the games:

- Most lines of the games that seem too fast are in 2-cycle mode. In Diddy Kong Racing's
  second race and in Beetle Adventure Racing those triangles take 63 to 73% of the
  drawing time, and in Banjo-Kazooie, which fits a console, 77%. So the mode by itself
  does not explain what is missing, and no console figure says what its lines cost.
- The measured errors point both ways. The kinds that are too cheap are rare in those
  games, and the kind that was too dear makes them faster still.

## Pixels that fail the depth test

A pixel behind what is there already costs about half to two thirds of one that is
drawn, and in many scenes a third to a half of the compared pixels are such. Which ones
fail stands in the depth image, and that is with the renderer: on the GPU, late, and not
the same with every driver. So the model keeps a coarse picture of it for itself
(`mupen64plus-core/src/rdp/rdp_depth.h`): one depth for every 8 pixels of 4 lines, from
the command words alone and in integers. The same input gives the same time on every
host, and it is in the savestate ([`PRDZ`](SAVESTATE_FORMAT.md)).

A drawing's depth in the middle of such a cell is compared with the cell's, and all its
pixels in the cell pass or fail together. It may lie behind by what the surface itself
changes over a pixel, or a surface would hide its own neighbour's edge. Decal mode
passes within that distance on either side. A cell takes a new depth if the drawing
covers half of it. Fill into the depth image clears it.

It does not know the depth that the CPU or the RSP writes, or what is drawn into the
depth image in another mode than Fill; and it has one depth image at a time, so a game
that changes to another and back starts from nothing. Nothing known counts as far away,
and there every pixel passes, as all did before.

How close it comes, against [Angrylion](https://github.com/ata4/angrylion-rdp-plus)
drawing the same commands (2026-12-26, no console in this): share of the compared
pixels that fail, and what the difference is worth in points of the scene's drawing time.

| Scenes | Exact | Model | Difference in drawing time |
|---|---|---|---|
| 15 of sm64-lightning's bench ROM | 4 to 55% | 3 to 54% | 0.0 to -0.6 points |
| Body Harvest, figure / bubble | 47 / 38% | 46 / 38% | -0.2 / 0.0 |
| Perfect Dark, flight | 51% | 50% | -0.2; single pictures up to -1.6 |
| Majora's Mask, night | 35% | 37% | +0.1 |
| Diddy Kong Racing, both races | 17 / 29% | 18 / 29% | 0.0 |
| Beetle Adventure Racing, five races | 11 to 23% | 14 to 25% | +0.1 to +0.2 |
| Conker's Bad Fur Day, two scenes | 11 / 18% | 12 / 19% | +0.1 / +0.2 |
| Banjo-Kazooie, concert / title | 6 / 10% | 9 / 11% | +0.3 / +0.1 |

It misses most in small opaque drawings, where the edge of a surface runs through a cell,
and finds too many in decals, whose tolerance is a pixel's change and not a cell's.

It is kept at N64 speed only. At full speed there is no such picture and no memory for
it, also for the titles whose drawing takes time there.

## The RSP on the bus

Accu64's test 1162 lets the RSP read 261 to 263 rows of 320 bytes while the RDP
draws the rest of a list, with the VI off. The list ends 9,445 to 9,736 Count
later: 48.8 cycles for each row. The row's own bus time, by the data sheet's
minimum times above, is 50.5, so drawing with depth and colour read loses 0.97
of what the RSP takes. Without the depth update it is 6,445 to 6,708 Count, or
0.66.

The other modes come from the timing tests, which ran with the VI off and with
it on. With every image in its own bank the difference is what a second user of
the bus costs the drawing. How much the VI fetched there is not known (it
depends on what lay in the picture, below), so only the
proportions are taken, set to meet test 1162 where both have the mode; without
the depth update, by the same 0.69 in every mode:

| Mode | 1-cycle | 2-cycle |
|------|---------|---------|
| No depth, colour written | 0.06 | 0.05 |
| No depth, colour read | 0.63 | 0.34 |
| Depth compared or updated, colour written | 0.58 | 0.75 |
| Depth compared or updated, colour read | 0.66 | 0.61 |
| Depth compared and updated, colour written | 0.84 | 1.09 |
| Depth compared and updated, colour read | 0.97 | 0.88 |

An RSP DMA row that comes while the RDP draws puts the end of the drawing off by
its bus time times this figure, averaged over the work since the RDP last idled:
which command is being drawn at that moment is not known. Fill, Copy and loads
do little but move data, so there the figure is 1, a **guess**. The images of
test 1162 share a bank and those of the timing tests do not; that the figure
does not depend on it is **inferred**.

Over nine titles the RSP's DMA holds the bus for 1.3% (Donkey Kong 64) to 4.9%
(Super Mario 64) of the drawing time. The PI's never reached 0.05% and is left
out. The RSP's DMA has a time of its own only with the RSP time slice, so
without it nothing is charged.

## The VI on the bus

The VI reads the picture while it is shown, line by line. Accu64 found out what
it reads: it stopped the VI and read its line buffer back
(docs/vi-line-buffer.md there; 432 fields foretold without an error). It reads
in blocks, one more than fit into the width:

| Mode (`VI_CTRL` bits 8 and 9) | A block | On a line between two rows as well |
|---|---|---|
| 0, anti-aliasing | 32 bytes of the row, the one above and the one below | 32 bytes of the row after those |
| 1, conditional | 48 bytes of the row; where a pixel is partly covered, all of mode 0 too | 48 bytes of the next row |
| 2, resampling | 64 bytes of the row | 64 bytes of the next row |
| 3, neither | 128 bytes of the row | nothing |

With the bus time of a read above, a line of a picture 320 pixels wide in 16
bits and mode 0 takes 452 of its 3,973 cycles, 11.4%; one 640 pixels wide between
two rows 30%. Of 66 games whose states were looked at, 48 use mode 0 and 7 mode 1.
Mode 1 is charged its 48 bytes only, which is **too little** where edges are
drawn: the coverage is in the hidden bits of the picture, which only the GPU has.

While lines are shown the drawing takes longer by the VI's share of the bus times
the figure for the drawing's mode, from the same pairs of timing tests as
above. Here the bank counts too: with the picture in the colour image's bank it
is 0.10 to 1.80, and 1.80 is depth and colour read, compared and updated.
Outside those lines the VI takes nothing.

Nothing of this is fitted to test 1162, which has the picture on as well as off:

| Test 1162, Count | Console | Model |
|------------------|---------|-------|
| The drawing with the picture on over off | 1.104 to 1.137 | 1.12 |
| 320 to 345 rows of the RSP, picture on | 13,513 to 15,556 | 13,100 to 14,200 |
| The same without the depth update | 9,667 to 10,678 | 8,700 to 9,400 |

Before, the VI's part was in the pixel rates, as an average over the field for
the picture of the timing tests, and Fill, Copy, loads and the modes with
compare or update alone had none. Two of Accu64's lists of triangles that read
the colour and have no depth, tests 1147 and 1152, were already too short here,
with the VI off; without that average a line is 8% and 14% too short (was 2%
and 9%).

## The CPU on the bus

Only with the CPU cost model (`docs/CPU_TIMING_INSTRUMENT.md`) and the RSP, the
RDP and the VI on times of their own, as N64 speed has them. The cost model charges an RDRAM access what it takes in an open page
on a free bus; `ri/rdram_bus.c` adds what it waits for. All of it is from Accu64
(revision 213c6c3b), tests 900 to 992 and 2840, and in whole RCP cycles:

| Wait | Cycles | From |
|---|---|---|
| Another row of the bank than the last, or a row that an RSP DMA closed | 5 | 8 to 10 PClock a load over 64 loads (#942), 6 to 10 for one (#2512), 7 between two line fills (#789 to #793) |
| Refresh, once a raster line | up to 52 | `RI_REFRESH` as libultra sets it; #2518 has 32 to 64 for each |
| The RSP's DMA: 128 bytes at a time | 19 a packet | #2840, below |
| The RDP | 13 beside a fill | #975 to #980, 16 to 23 PClock a load |
| The VI, the AI, the PI | none | #960 to #992, -3 to 3 PClock a load |

During an RSP DMA the CPU gets the bus between two packets. It keeps it for 12
cycles, or 22 where both are in one bank and each has to open its row again. It is
next if it asked 12 cycles before the packet ends; if not, it waits for one packet
more. These four numbers are fitted to the loop of loads in test 2840, and give
its other figures too. Loads in 12,000 Count, and what the RSP moves meanwhile:

| Loop | Console | Model |
|---|---|---|
| The RSP's bank | 387 to 394, 48,608 to 50,144 bytes | 386, 48,533 |
| The same, one clock more in the loop | 263 to 269, 65,792 to 67,456 | 266, 66,172 |
| The other bank of the chip | 319 to 326, 77,592 to 79,640 | 318, 79,578 |
| Another chip | 319 to 325, 77,592 to 79,384 | 318, 79,578 |

Tests 948 to 959, another loop, have 27 to 32 PClock a load; the model has 28.

What is a **guess**: beside drawing that is not a fill the CPU waits in
proportion to what a second user of the bus costs the drawing (the table under
"The RSP on the bus"). What is left out: a DMA that starts between the moment an
access is charged and the moment it gets the bus is missed. When in the line the
refresh comes is not known, and nothing here depends on it.

The CPU's accesses hold up the drawing as well. Accu64's CRP1 (test 1510) has a CPU that
misses a cache every 48 Count, 26 times in 1,536 Count, while the RDP draws
sixteen times 96x224 pixels with colour read and no depth, beside a visible
picture. The drawing alone took 671,523 to 672,394 Count. Its interrupt came
later by:

| Each access | Console, Count | Model |
|---|---|---|
| Instruction line, 32 bytes read | 125,944 to 130,568 | 128,724 |
| Data line, 16 bytes read | 121,336 to 124,424 | 121,492 |
| Data line read, another written back | 145,912 to 150,535 | 150,388 |

CRP1 takes turns between two rows of one bank, so each read opens a row. CRP2
(test 1597) and CRP3 (test 2443) have the same drawing and 1,024 accesses, 48 and
96 Count apart, and also take turns between two banks, where both rows stay open:

| 1,024 accesses | Console, Count | Model |
|---|---|---|
| CRP2, data line read, row opened | 8,186 to 10,888 | 9,264 |
| CRP2, the same, row open | 6,010 to 7,432 | 6,168 |
| CRP3, what writing another line back adds, rows opened | 1,784 to 2,311 | 1,804 |
| CRP3, the same, rows open | 3,320 to 3,719 | 3,407 |
| CRP2, how much less a read takes in open rows | 1,393 to 3,983 | 3,096 |
| CRP3, the same for a read and a line written back | 1,395 to 4,367 | 1,493 |

For what writing back adds, these are the ranges that both of CRP3's places have.
An access keeps the bus from the drawing for so many RCP cycles:

| | Opens its row | Row open |
|---|---|---|
| Instruction line read | 18.8 | 12.8, a **guess**: it saves what the data line does |
| Data line read | 17.9 | 11.9 |
| Word read | 16.1, a **guess**: what the row costs a line | 10.1 |
| Data line written back, and a word written, a **guess** | 9.5 | 6.6 |

A line read in the bank of the colour or the depth image costs 7.5 more, a word
2.4: the drawing has to open its row again too. The lines are chosen to be inside every range above, with 0.63 for this mode (the
table under "The RSP on the bus") and the VI's share on top. Where the lines of one
bank are written back, a read finds the row that the write before it opened, which
is why writing back adds so little there. The 11.9 is close to the 12 cycles that
the RSP loses for the CPU's word in an open row, which was measured another way.

Several figures are close to the edge of their range: a later change to how long
drawing takes can leave one without being wrong itself.

The drawing loses that times a figure for its mode. For an RSP DMA that is the
table under "The RSP on the bus", which was measured with rows of 320 bytes. The
short accesses of the CPU cost a drawing with depth no more than one without:

| Drawing, 1-cycle | The CPU reads | Bank | Console, RCP cycles for each | Model |
|---|---|---|---|---|
| Colour read, depth compared and updated | a halfword | another | 6.5 to 8.3 | 7.1 |
| | | the colour's | 10.8 to 13.0 | 13.0 |
| Colour read, no depth | a word or halfword | another | 5.9 to 7.3 | 6.8 |
| | | the colour's, a page of the drawing | 12.1 to 13.4 | 12.5 |
| Depth compared and updated, colour written | a line, its row opened | another | 9.6 | 9.6 |
| | | the depth's | 13.1 | 13.6 |
| | | the colour's | 14.1 | 13.6 |

So the CPU's figure is the table's, but at most 0.63, and 0.54 with depth and no
colour read. The first two are Accu64's test 1510, parameter 1
("CPU halfword read placement and cadence" there) and parameters 19 to 21 (NZC1
to NZC3), in Count for a whole drawing; the last is sm64-lightning's lab ROM
(revision e1e6ebf, docs/optimization-notes.md, "Per MB"), which gives no range.
How long the first one drew is **inferred** from what its long list took more than
its short one, and the ranges of the second use the model's length of its drawing.
Not met: a read of another page in the colour's bank held the second one up 11,536
to 13,086 Count, about 8% more than the model has.

What the CPU's figure rests on in each mode:

| Drawing | Figure | Status |
|---|---|---|
| 1-cycle, colour read, no depth | 0.63 | **Measured**: CRP1 to CRP3, NZC1 to NZC3 |
| 1-cycle, colour read, depth compared and updated | 0.63 | **Measured**: test 1510, parameter 1, with an **inferred** length of its drawing |
| 1-cycle, depth compared and updated, colour written | 0.54 | **Measured**: sm64-lightning's lab ROM |
| 1-cycle, depth only compared or only updated | 0.63, 0.54 without colour read | **Guess**: as with both |
| 2-cycle | 0.05 and 0.34 without depth, 0.54 to 0.63 with it | **Guess**: the RSP's, but no more than in 1-cycle mode |
| Fill, Copy, loads | 0.63 | **Guess**: the RSP's figure is 1, itself a guess |

In 24 real
frames of Super Mario 64 sm64-lightning found 8.0 to 9.3 cycles for a miss in a
bank without the picture and 10.6 to 12.6 in the colour's.

A row counts as open if the CPU's last access to its bank left it so and no RSP DMA
has used the bank since. In a bank that holds the colour image, the depth image or
the picture on the screen it never does, since the drawing and the scanout open rows
of their own there. For the picture on the screen that is a **guess**. A texture load opens rows in the bank of the texture image too; that is left
out, as it lasts only as long as the load. That
writing costs no more in the drawing's banks is a **guess** too.

## How long the RSP waits for its DMA

At N64 speed, with the RSP's stall timing. The data moves the moment microcode or
the CPU asks for it; `DMA_BUSY`, `DMA_FULL` and their bits in `SP_STATUS` stay set
as long as a console's DMA would run, and the microcode waits for them on its own
clock. A DMA takes the packets of the bus model above (a doubleword a cycle and 3
for each 128 bytes) and 12 cycles once, before the first of a queue.

| Figure | Console | Model |
|---|---|---|
| Setup, from SGI's RSP Programmer's Guide, "DMA" | 6 to 12 | 12 |
| One doubleword: the RSP sees `DMA_BUSY` clear (Accu64 DSV6, VI off) | instruction slot 16 | 16 |
| One row of 64, 72, 128, 136 bytes, in Count beyond no DMA (#2406, middle of the bracket) | 24, 24, 32, 40 cycles | 23, 24, 31, 35 |

The setup is an **estimate**: the rows' brackets are wide enough for 6 and for 12.
12 is used because the doubleword, the closer measurement, fits it and not 6; that
a slot of DSV6 is one cycle after the start is **inferred**. Left out: with a
picture on, the doubleword takes 2 to 5 cycles more; the RDP slows the DMA; and DMEM
and IMEM have one port, which the DMA takes from the program.

## A console's window for the cartridge load

This is not RDP time, but it is a console figure for two other timed parts, the
cartridge bus (`pi_dma_cycles`) and the RSP's pipeline (`rsp/rsp_timing.h`).

The 6105 IPL3 has the RSP wait in a four-instruction loop while the CPU loads
the first megabyte of the cartridge, and count the passes. The RSP boot code of
Ocarina of Time and Jet Force Gemini tests what is left of the count, and takes
the machine for a copy unless it is 0x4c000 to 0x4ffff. The games run on
consoles, so a console makes 1,769,473 to 1,785,856 passes during the load: the
load takes that many times as long as a pass, within 0.5% of the middle.

The model makes 1,778,541 passes: 2048 pages of 6079 clocks for the load, seven
clocks a pass. Neither number was fitted to this. The window bounds only their
ratio. `emu.unit.rsp_stall_timing` checks that the count stays inside it, and
`emu.unit.pi_dma_time` the length of the load.

## What needs a measurement

No console was available. The numbers that are not measured, the one that
matters most first. Update rates are from 3,000 fields of a title with every
guess at its low end and then at its high end; costs are the change of a
title's whole drawing time over 31 titles, before the rates of 2026-12-23.

1. **Lines in 2-cycle mode**, and with a 32-bit colour image: the fixed cost of
   a line is known in 1-cycle mode only. Measure one triangle strip at widths of
   1 to 64 pixels.
   Majora's Mask draws about 2,000 such lines a picture in its file menu, and
   loads 3,080 lines by Load Tile (3). With two named files a console misses the
   next field there; the model needs 7% more to do so, and with empty files it
   may take at most 10% more.
2. **Failing pixels** in 2-cycle mode without colour read, with the depth image in
   the colour's bank, with depth only compared, and into a 32-bit image. The lab ROM
   that gave the other rates would do.
3. **Fill at other widths, Copy, and Load Tile by lines.** Measure Fill at widths of
   4 to 160 pixels.
4. **What the RSP's DMA costs the drawing** in the modes Accu64's test 1162 does
   not have, and Fill and loads. The same test with another mode would do.
5. **What a CPU access costs the drawing** in 2-cycle mode, with depth only
   compared, in Fill, Copy and loads. Accu64's CRP1 with other modes would do.
6. **Triangle setup**: a command word a cycle. Measure many triangles of one
   pixel.
7. **Atomic primitives** (30 to 40 cycles) and **palette loads**: under 1% in
   every title.
8. **32-bit colour images** and **the VI in the depth image's bank**: none of
   the 31 titles draws to one or shows the other. The VI there is charged as if
   it had a bank of its own.
9. **Lines of a triangle that are stepped over**: beside the scissor, in 2-cycle
   mode, with depth, and with an interlaced scissor, where every line above it is
   charged but only every other one inside it. The one price is a fit over frames
   that mix the modes.
10. **What a triangle has beside the scissor**: charged nothing, though a cost is
    documented. Measure the same triangle once inside the scissor and once with
    100, 200 and 300 pixels past its right edge, without depth, in 1-cycle and in
    2-cycle mode. The racing games have many such pixels, Diddy Kong Racing's
    second race about 98,000 a picture; how much that is of what they miss is
    not known.

Updates a second over 3,000 fields, against the model before 2026-12-23, where
Fill and loads cost about half and a line one cycle and whole groups of pixels:

| Title | Fill and loads | Lines as well | The VI as well |
|-------|----------------|---------------|----------------|
| Yakouchuu II | 0.83 | 0.83 | 0.75 |
| Perfect Dark | 0.81 | 0.81 | 0.81 |
| Nintama Rantarou | 0.99 | 0.93 | 0.82 |
| Ocarina of Time | 0.96 | 0.94 | 0.89 |
| South Park Rally | 1.00 | 0.92 | 0.89 |
| SD Hiryuu no Ken, Pro Mahjong Tsuwamono | 0.97, 0.98 | 0.97 | 0.96 |
| GoldenEye 007 | 0.97 | 0.97 | 0.97 |
| Razor Freestyle Scooter | 1.00 | 0.99 | 0.99 |

The last column is the one before it times what the VI alone changed. The RSP's
DMA, which came between the two, changed no title by more than 1%. The VI was
run on 12 titles: these nine, Super Mario 64, Conker and Shadows of the Empire,
which it changed by 0.6% at most.

Before the VI, 21 of the other 22 titles stayed within 0.3%. Shadows of the
Empire takes another path through its menus after the smallest change (1.07), so
it says nothing.

## Picture rates on a console

New pictures a second in captures whose uploaders name a real console, counted
as frames that differ from the one before, and on the same scenes here at N64
speed (2026-12-24, Intel, one run each). Ocarina's 20 and 30 are its published
rates. The captures are 60 frames a second except Yakouchuu II's, which is 30.

Ours are finished pictures, whether or not they differ from the one before, so where a
game draws the same picture twice ours is too high. GoldenEye's blood after the gun
barrel was such a scene and is no longer here. The other rows were not checked for it;
the comparison in ADR-0026 counts both sides alike.

| Scene | Console | v0.2.0 | With the rates above |
|---|---|---|---|
| Ocarina of Time, play / pause menu | 20 / 30 | 20 / 30 | 20 / 30 |
| Ocarina of Time, file menu | 30 | 60 | 30 to 33 |
| Majora's Mask, file menu with two named files | 30 | 60 | 60 |
| Nintama Rantarou, logo fade | 30 | 60 | 30 |
| Nintama Rantarou, title fading in | 10 to 12 | 20 | 20 |
| Yakouchuu II, title | 15 | 15 to 20 | 15 |
| GoldenEye 007, gun barrel | 30 | 60, then 30 | 30 |
| Perfect Dark, flyover before Defection | 7 to 17 | 17 to 20 | 12 |
| Conker's Bad Fur Day, N64 logo scene | 17 to 30 | 10 to 16 | 10 to 16 |

A scene can only show a picture on a field, so a rate is a bound on the time of
a frame and not a measurement of it. Where the model is still faster than the
console, the CPU's waits for the bus are the largest part known to be missing.
Conker's logo scene is the one place found where it is slower. It runs at the
same rate without this option, so the drawing time is not the cause; the CPU's
cost is (`CountPerOp`: 3 gives 13, 2 gives 19 and 1 gives 29 there). The table
has the 3 this cartridge was charged until 0.4.0; since then it is 2, and N64
speed uses the CPU cost model instead.

## Which scenes say something about drawing time

A scene that keeps its rate when drawing takes longer cannot show whether the prices
above are right, however well it fits. To find out, the drawing, the RSP's work or the
CPU's work was made 5% slower by itself, from three start phases each (2026-12-26, this
branch). How much longer a picture took, against its distance from the console
(minus: too fast):

| Scene | Off the console | Drawing | RSP | CPU | Says something about drawing time |
|---|---|---|---|---|---|
| Beetle Adventure Racing, 1 / 2 / 3 / 5 | -7.6 / -6.3 / -6.7 / -10.9% | +4.1 / +4.6 / +2.7 / +3.4% | 0 | +0.4 to +1.1% | yes |
| Beetle Adventure Racing 4 | -2.4% | +1.8% | 0 | +1.3% | little |
| Diddy Kong Racing, second race | -6.7% | +5.1% (3.4 to 8.5) | +1.3% | -0.2% | yes, roughly |
| Diddy Kong Racing, first race | -2.3% | +1.0% | +1.0% | +1.5% | no: its start phases differ by 2% |
| Banjo-Kazooie, title | +0.2% | +4.7% | +0.3% | +2.4% | yes |
| Banjo-Kazooie, concert | +0.7% | +1.5% | 0 | +0.2% | little: it would also fit with 5% less |
| Body Harvest, figure | +2.8% | +3.5% | +0.4% | 0 | yes |
| Body Harvest, bubble | 0.0% | 0 | -1.1% | 0 | no |
| Perfect Dark, flight | -1.0% | +3.1% | 0 | +1.9% | yes, with the CPU's time |
| Majora's Mask, night | +4.4% | +2.6% | +0.4% | +0.6% | yes |
| Conker's Bad Fur Day, logo | -2.1% | +2.4% | -0.2% | +4.9% | little: mostly the CPU's time |
| Conker's Bad Fur Day, the scene after it | -5.1% | +0.9% | +1.0% | +0.2% | no: drawing would have to take about 30% longer |

## What it leaves out

- **The exact depth image.** Which pixels fail the depth test comes from a coarse
  picture of it, above.
- **What the RDP takes from the RSP and the VI**, and without the CPU cost model
  what it and the CPU take from each other. Scenes that depend on this are charged
  too little.
- **The command FIFO.** `DPC_CURRENT` reaches `DPC_END` at once, so microcode
  never waits for room and a graphics task ends earlier than on a console.
- **Which cycles stall.** `DPC_BUFBUSY` and `DPC_PIPEBUSY` read the same (they
  are within 0.1% in the timing tests), and `DPC_TMEM_BUSY` counts the loads
  first. RSP microcode reads the counters as they were at the last list or Sync
  Full, like `DPC_CLOCK`.
