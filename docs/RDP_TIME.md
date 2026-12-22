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
| Fill and Copy | 64 bits a cycle | Peak rate, Programming Manual 12.1 and n64brew. A lower bound: RDRAM row changes are not counted |
| Load Block, Load Tile | 64 bits a cycle and a cycle a line | Peak rate. A lower bound, as above |
| Load TLUT | 1 cycle an entry | **Inferred**: an entry fills one 64-bit TMEM word |

The depth-tested and updated entries, and those without depth, are the
measurements with the VI on; the compare-only and update-only entries exist only
with it off, so for those the VI's bank changes nothing. A bank is a megabyte.
The tests have no case with the VI in the depth image's bank alone; it is
charged as three separate banks.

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
