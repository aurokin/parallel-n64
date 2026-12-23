# RDP time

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

It is on with the core option `parallel-n64-accurate-timing`, and by itself with
`PARALLEL_N64_DEVICE_TIME=dp`, which needs neither the RSP time slice nor PI
time. Off, a Sync Full is immediate, as before.

## Constants

Cycles are RCP cycles, 62.5 MHz. The columns say how close each constant is to
a measurement on a console.

| Cost | Value | Basis |
|------|-------|-------|
| 16-bit pixel, 1-cycle and 2-cycle mode, by colour read, depth compare, depth update, and which of the colour image, the depth image and the picture the VI reads share an RDRAM bank | 1.05 to 5.29 cycles, 64 entries | **Measured.** The average times of [RDP-Timing-Tests](https://github.com/Thar0/RDP-Timing-Tests) for a 320x240 rectangle, less the line cycle below. The unit test holds the model to them within 0.5% |
| A line of a primitive | 1 cycle | n64brew, RDP pipeline: one dead cycle a line. The timing tests have one width only, so they cannot separate it from the pixel cost |
| A primitive in atomic mode | 35 cycles after its last span | Programming Manual 12.2: 30 to 40 null cycles. The middle is a **guess**; not measured |
| Partly covered groups | a span is widened to groups of 8 pixels | **Inferred** from the span buffer size noted with the timing tests. Decides what small triangles cost; not measured |
| Sync Pipe, Sync Tile, Sync Load | 50, 33, 25 cycles | n64brew, RDP commands, which gives them as measured |
| Any other command | 1 cycle | n64brew, RDP commands |
| Triangle and rectangle commands | 1 cycle per 64-bit word | **Inferred** from the width of the command bus. No measurement of edge setup was found |
| 32-bit colour image | 0.84 cycles more per colour access of a pixel | **Inferred**: the colour read costs that much per 16 bits in the timing tests |
| Fill and Copy | 1.04 cycles a doubleword touched and 1.52 a transaction of up to 16, for each line | **Derived** from the RDRAM's minimum times, below. A lower bound |
| Load Block, Load Tile | 1.04 cycles a doubleword and 3.04 a transaction of up to 16, for each line | **Derived**, as above. A lower bound |
| Load TLUT | 1 cycle an entry | **Inferred**: an entry fills one 64-bit TMEM word |

The depth-tested and updated entries, and those without depth, are the
measurements with the VI on; the compare-only and update-only entries exist only
with it off, so for those the VI's bank changes nothing. A bank is a megabyte.
The tests have no case with the VI in the depth image's bank alone; it is
charged as three separate banks.

## Fill, Copy and loads

These move 64 bits a cycle over the RDRAM bus (Programming Manual 12.1,
n64brew) and have no slower stage before or behind them, so whatever the bus
does beside moving data adds to their time. The data sheet of the console's
RDRAM type (OKI MSM5718B70) gives the least it can be, in clocks of a quarter
RCP cycle:

| Part | Clocks | Charged as |
|------|--------|------------|
| Start of a request to its first data, and the gap behind the data | 4 + 2 for a write, 10 + 2 for a read | each transaction, at most 128 bytes (n64brew, RDRAM interface) |
| Another row of 2 KB in the bank | 30 if the old one was written to, 22 if not | spread over the row's 256 doublewords |
| Refresh | 52 RCP cycles in each video line of 3972, as the boot code programs it | spread over everything |

A cleared line of 320 16-bit pixels takes 91.0 cycles, where the peak rate gives
80. The RDP's own share of the hand-over between transactions is not known and
not charged. An independent figure agrees: n64brew's measured clear of 1 MB by
RSP DMA is 19.7 cycles for each 128 bytes; the same sum gives 18.2, and the
peak rate 16.

`DPC_TMEM_BUSY` counts only the doublewords written to TMEM: n64brew has it
stop while a load waits for RDRAM.

## What needs a measurement

No console was available. The numbers that are not measured, the one that
matters most first. Update rates are from 3,000 fields of a title with every
guess at its low end and then at its high end; costs are the change of a
title's whole drawing time over 31 titles.

1. **How partly covered groups are charged** (8 pixels; 1 to 16 tried): -32% to
   +36% of the drawing time. Measure one triangle strip or rectangle at widths
   of 1 to 17 pixels.
2. **Rejected pixels**: up to -35% if every one were charged as rejected. The
   rate is measured; what is missing is which pixels are rejected, which the
   machine side does not know.
3. **Fill and load rates above the derived minimum.** Measure Fill at widths of
   4 to 320 pixels, and Load Block and Load Tile by size.
4. **Triangle setup**: a command word a cycle. Measure many triangles of one
   pixel.
5. **Atomic primitives** (30 to 40 cycles) and **palette loads**: under 1% in
   every title.
6. **32-bit colour images** and **the VI in the depth image's bank**: none of
   the 31 titles draws to one or shows the other.

The first and third are the ones that change a game's speed. One at a time, over
3,000 fields:

| Title | Moves with | Update rate |
|-------|------------|-------------|
| South Park Rally | groups of 16 pixels | 0.96 |
| Pro Mahjong Tsuwamono | Fill at twice its peak-rate cost | 0.98 |
| Nintama Rantarou | Fill at twice its peak-rate cost | 0.99 |
| Shadows of the Empire | any change, in no order | 0.97 to 1.07 |

Shadows of the Empire takes another path through its menus after the smallest
change, so it says nothing about a single number. Indiana Jones, Super Mario 64
and Cruis'n Exotica stay within 0.5% with every guess at either end.

Charging Fill and loads their derived minimum in place of the peak rate left 28
of 31 titles within 0.7% of their update rate. Triple Play 2000 went to 0.96 and
Yakouchuu II to 0.98.

## What it leaves out

- **Rejected pixels.** Every pixel is taken to pass the depth test. A rejected
  one costs 44% to 96% as much, by mode, but which are rejected is known only on the
  GPU. Scenes with much hidden overdraw are charged too much.
- **The bus.** The CPU, the RSP and the PI take nothing from the RDP, and it
  takes nothing from them. Scenes that depend on this are charged too little.
- **The command FIFO.** `DPC_CURRENT` reaches `DPC_END` at once, so microcode
  never waits for room and a graphics task ends earlier than on a console.
- **Which cycles stall.** `DPC_BUFBUSY` and `DPC_PIPEBUSY` read the same (they
  are within 0.1% in the timing tests), and `DPC_TMEM_BUSY` counts the loads
  first. RSP microcode reads the counters as they were at the last list or Sync
  Full, like `DPC_CLOCK`.
