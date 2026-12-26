# Savestate trailers

A ParaLLEish savestate is the Mupen64Plus `M64+SAVE` layout (version
`0x00010000`): a fixed-length body written by
`mupen64plus-core/src/main/savestates.c`, then the event queue section, then
the trailers. Readers that do not know a trailer ignore it, so newer cores load
older states. All trailer fields are little-endian on every host.

## Body

The body's layout is Mupen64Plus's and is not described here, with one
exception. The PI's four domain 2 timing registers follow the four of domain 1.
States saved before the writer was fixed hold domain 1's values in the
domain 2 slots; they load, and domain 2 (save memory, the 64DD) uses the
cartridge's timing until the game writes its registers again.

MI repeat mode is in the body: MI_MODE's repeat bit and count are bits 7
and 6:0 of the MI init mode word, so a state saved between the MI_MODE write and
the store it repeats continues as the saving run did.

## Event queue section

132 bytes: the pending events as `(type, count)` pairs, the terminator
`0xFFFFFFFF`, then zeros to the end. The queue holds at most 16 events
(`EVENT_QUEUE_CAPACITY`; adding a 17th is refused and logged, and the event is
lost, as it always was), so 16 pairs and the terminator fill it exactly. The
trailers start at its end.

The events are in the order they will be taken, and `count` is the COP0 Count
at which each is due. The core keeps each event at a 64-bit master time, of
which Count is a 32-bit view; the whole times are in the `PRMC` chunk. This
section stays the authority on what is pending and in which order.

States saved before the section had a fixed size end the queue at its
terminator and start the trailers (or end) right after it. A reader tells the
two apart by what follows the terminator: zeros up to the 132nd byte mean the
fixed section, anything else (a trailer tag, or the end of the state) the
older layout. Cores from before the fixed section read a newer state's queue
but look for the trailers right after the terminator, find zeros, and load it
without its trailers (or, depending on the queue length, some of them); their
trailer reading is bounded by the state's size, so this is safe.

## Order

1. `PRDP`, when ParaLLEl-RDP is the renderer: 12 bytes, `"PRDP"`, version 1,
   the RDP's running primitive count that seeds its noise (0 when a state
   has none). It has no length field; a reader recognises it by tag and version.
2. Self-describing chunks: a 4-byte tag, a `u32` version, a `u32` payload
   length, then the payload. A reader skips chunks it does not know, or does
   not know the version of, by their length. Currently `PRCP`, `PRMC`, `PRPI`,
   `PRSI`, `PRVT`, `PRAI`, `PRPL` and `PRSP`, then `PRTS` with the RSP time slice,
   `PRRG` and `PRTL` when ParaLLEl-RDP is the renderer, `PRAT` with the accurate-timing option, `PRDT` with RDP time, `PRDZ` with that and the RSP time slice,
   then, when ParaLLEl-RDP is the renderer, `PRVI`, `PRDC` and `PRHR`, then `PRCT`
   while the CPU cost model is on, `PRRB` with that or the RSP time slice, `PRTP`
   with a cartridge in the Transfer Pak, `PRDD` with a 64DD disk, and last `PRIQ`.

Every state of a configuration (renderer, RDRAM size, Transfer Pak, 64DD) has the same size, and
equal machine states give equal bytes: the queue section and every trailer
have fixed sizes. `retro_serialize_size` measures a state without calling the
renderer or reading machine state, so it answers from content load on, before
the first frame (RetroArch sizes its rewind buffer then, and its run-ahead and
netplay buffers once); the size depends only on the RDRAM size the
configuration gives (`main_configured_rdram_size`, known once the ROM is open)
and on whether ParaLLEl-RDP is the session's renderer, whose chunks are written
for the whole content session even while its context is lost.
`retro_serialize` refuses (writes nothing, returns false) a buffer smaller than
the state. Saving and loading wait for the first frame: before it the device is
not powered on and the CPU has no PC, and a loaded state would be overwritten
when emulation starts, so both return false.

Before a save writes RDRAM, and before a load reads it, the renderer finishes
the commands it has taken, so the saved RDRAM holds their writes and the
renderer trailers describe the same moment.

## `PRCP` version 1: COP0 state outside the body

Written in every state, the first chunk, 32 payload bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | Context, bits 63:32 |
| 4 | 4 | BadVAddr, bits 63:32 |
| 8 | 4 | EntryHi, bits 63:32 (region in 31:30, VPN2 39:32 in 7:0, the rest 0) |
| 12 | 4 | EPC, bits 63:32 |
| 16 | 4 | XContext, bits 63:32 |
| 20 | 4 | ErrorEPC, bits 63:32 |
| 24 | 8 | the CP0 latch: the 64-bit source of the last MTC0/DMTC0, which MFC0/DMFC0 of the nonexistent registers 7, 21-25 and 31 read; bits 31:0, then 63:32 |

The body stores bits 31:0 of every COP0 register, so these six 64-bit
registers need their upper halves here. The body's TLB entries hold the whole
VPN2 (39:13) and the region in a state with `PRCP`, and the load takes them as
they are. A load reads `PRCP` before it sets PC, which goes through the TLB.

The body's word for register 1, Random, also holds where its countdown is:

| Bits | Content |
|---|---|
| 5:0 | the value |
| 15:8 | how long it has been there: Count ticks, below the ticks an instruction is charged |
| 23:16 | after a write to Wired, how long until Random restarts at 31, in Count ticks; 0 otherwise |
| 29:24 | with 23:16 not 0, the Wired from before that write, which the countdown follows until then |
| 30 | an instruction is charged half a Count tick (GoldenEye 007, Quake II and Gauntlet Legends at full speed), and one half is not in Count yet; 0 otherwise |

With the CPU time switch on, the unit is instructions in place of Count ticks.
Older states hold the last value the program read, or 31, and a load goes on
from there.

A state without `PRCP` (saved before it existed) loads as such states always
have: each upper half is what a 32-bit program leaves there given the low half
(the sign extension, for EntryHi the region and VPN2 39:32 from bit 31, for
XContext the region bit only), the latch keeps the loading process's value,
and a TLB entry for 0x80000000 and up with VPN2 39:32 and the region 0 gets
VPN2 39:32 all ones and region 3 (earlier cores kept VPN2 31:13 only and
wrote the region as 0).

The FPU needs nothing here: FCR31 (with its causes, flags and enables) is in
the body.

## `PRMC` version 1: the master clock

Written in every state, after `PRCP`, 212 payload bytes
(`SCHEDULER_SAVE_SIZE`):

| Offset | Size | Field |
|---:|---:|---|
| 0 | 8 | `now`: master time, a signed count of 187.5 MHz units (2 per CPU pipeline clock, 3 per RCP clock, 4 per COP0 Count tick) |
| 8 | 8 | `count_base`: the master time at which Count read zero; Count is `(now - count_base) / 4`, truncated to 32 bits |
| 16 | 4 | number of pending events, at most 16 |
| 20 | 192 | 16 entries of 12 bytes, in the order of the queue section: type (4), master time at which the event is due (8, signed); unused entries are zero |

Master time zero is the instant at which Count would have read zero at
power-on. A write to Count moves `count_base` and nothing else. An event is
taken at the first Count tick at or after its time, which is the `count` the
queue section lists it at; a time need not fall on a tick.

A load takes what is pending, and its order, from the queue section, and the
clock and each event's time from this chunk. The chunk is used only if it is
well formed and its clock reads as the Count in the body; an entry is used
only if it has the type and falls on the Count that the queue section gives
at the same position. Anything else is converted from Count, as below, so a
tool that edits the queue section need not edit the chunk.

A state without `PRMC` (saved before it existed) loads as the same machine
with the clock of one whose Count was never written: `now` is four times
Count and `count_base` is zero. Each event gets the time nearest to now at
which Count reads its `count` (up to half the Count range behind or ahead),
with two exceptions. The Compare event gets the next time at or after now.
The Count wrap marker (the `SPECIAL_INT` at Count 0) gets the next wrap ahead
when the state says the last wrap has been serviced (`PRIQ`, phase 1). In a
state without that phase the marker gets the nearest zero like every event;
while Count is in its lower half that is the wrap behind, where the saving
core may have meant the wrap ahead, which the state does not say (the load
takes phase 1 then, see `PRIQ`). Every event is then due at the Count it was saved with, and its
order is unchanged, so the state continues exactly as it would have on the
core that saved it. A master time that conversion could not recover shows
only in the `PRMC` chunks of later saves, until the event is taken or queued
again.

## `PRIQ` version 1: the event queue's wrap phase

Written in every state, the last chunk, 1 payload byte:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 1 | the wrap phase: 1 once the wrap marker (the `SPECIAL_INT` at Count 0) of the last Count wrap has been serviced, 0 before |

With `PRIQ` the event queue section is an exact checkpoint: the queue the
saving run goes on with, in its order, and `next_interrupt` in the body is
that queue's. A load restores the queue as listed and the phase. Every engine
queues its events again one by one before the state is written, as a load
without the phase does, and goes on with that queue. (The former x86-64
recompiler went on with its live queue; its states load the same way.)

The phase matters below Count 0x10000000: a new event goes ahead of the
marker only once the marker has been serviced, and the marker refuses
service above Count 0x10000000. A load that took another phase than the
saving run's could put the next VI behind a serviced marker, where it waits
a whole turn of Count (2^32 Count, about 92 s of emulated time). Above Count
0x80000000 queueing an event sets the phase to 0.

States from earlier cores have payload 2 (every engine but the former
x86-64 recompiler) or no `PRIQ` (builds without that recompiler, and cores
before the chunk). Such a load queues the events again one by one under the phase
the state implies:

- Count above 0x80000000: 0.
- Count above 0x10000000: 1 (no ordering consults it there).
- Count up to 0x10000000, with a `PRMC` entry for the marker: 0 if the
  marker's master time is at or before `now` (the wrap just passed, not yet
  serviced), 1 if it is after (the next wrap).
- Otherwise 1. A wrong 1 lets later events go ahead of an overdue marker,
  which is then serviced at the next wrap instead of at once; servicing only
  moves the marker to the next wrap, so nothing else changes. A wrong 0 is
  the hold above.

Earlier cores kept the loading session's phase for these states, so a
session past Count 0x80000000 loading one saved just below 0x10000000 could
hold its next VI for a turn of Count. Cores that know `PRIQ` read a newer
state's phase and restore its exact queue, whatever engine saved it; cores
from before `PRIQ` skip the chunk.

## `PRPI` version 1: PI bus write in flight

Written in every state, 4 payload bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | the value a CPU write to cartridge space (or the IS-Viewer) put on the PI bus, while that write is in flight (PI_STATUS IO-busy without DMA-busy); 0 otherwise |

A CPU write keeps the PI IO-busy for a short while (about 100 Count); the next
cartridge read during it returns this value and finishes the write
(`pi/cart_rom.c`). The write's end is its PI event, stored in the event queue
section. Outside a write the value cannot be observed, so it is written as 0
and equal machine states give equal bytes.

A state without `PRPI` (saved before it existed), or with a version this
core does not know, loads with no write in flight: IO-busy is cleared and the
write's PI event is dropped, since the value it would return is unknown.

## `PI_STATUS`: the buffer of the last cartridge load

The body's `PI_STATUS` word has the register in bits 7:0. For Rocket: Robot on
Wheels bits 31:8 are the RDRAM address of the last cartridge load, zero once a
CACHE instruction has dropped data cache lines since (`pi_controller.c`,
`cpu_has_buffer_cached`). For every other title they are zero, as in older states.
Version 0.3.0 loads the whole word, so there the game can read the address in the
register's upper bits.

## Device time chunks

`PRSI` and the chunks after it up to `PRSP` hold the state of device time, a
development switch (`mupen64plus-core/src/main/device_time.h`) that goes when
the timing epoch lands. They are written in either setting, so every state
has the same size; a device without device time leaves its fields at their
idle values. A state belongs to the setting it was made under.

## `PRSI` version 1: SI transfer in flight

Written in every state, 4 payload bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 1 | Bit 0: 1 while a DMA from the PIF is in flight: PIF RAM holds the answers and RDRAM has not received them yet. Bits 1 to 7: the paks, bits 0 to 6 |
| 1 | 3 | little-endian. Bit 0: 1 while PIF RAM holds a CIC challenge's response instead of a joybus frame. Bits 1 to 18: machine time until the PIF has parsed the frame last written to it, 0 if it has; they are 0 in states of cores that charged the parse to the read. Bits 19 to 23: the paks, bits 7 to 11 |

The paks are three bits for each port from port 1 up: bits 0 and 1 the pak
the game last saw in the controller (0 none, 1 Controller Pak, 2 Rumble Pak,
3 Transfer Pak), bit 2 set until a status command has told the game that it
is a new one. An empty slot is 0, but 4 in port 1, so port 1 is 0 only in
states of cores that did not save the paks. A pak that is not the one in the
state is a new one to the game; in a state without paks it counts as an old
one. Cores that did not save the paks take bits 19 to 23 for parse time, so
their first read after loading a state with a pak in port 3 or 4 completes late.

A DMA from the PIF samples the controllers and answers the joybus frame when
it is requested, and copies the 64 bytes to RDRAM (at SI_DRAM_ADDR as it then
is) when it completes. Its completion is its SI event, stored in the event
queue section; SI_STATUS's busy bits are in the body. A state made with
SI time and loaded without it (N64 speed into full speed) still completes the
transfer at that event: the bytes reach RDRAM and both busy bits clear.

A state without `PRSI`, or with a version this core does not know, loads with
no read in flight and PIF RAM taken as a joybus frame. Cores that did not
write the chunk copied a read's bytes to RDRAM at the request, so their
states have nothing left to deliver.
Version 0.3.0 and older do not deliver a pending read at full speed, nor at
N64 speed, which had no SI time there. A state saved here with a transfer
under way loses that read in them; after a CPU store to PIF RAM the SI stays
busy.

## `PRVT` version 1: VI raster

Written in every state, 28 payload bytes, little-endian. Times are machine
times: signed 64-bit counts of 187.5 MHz units, as in `PRMC`.

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | Line of the field the raster is on, from 0 |
| 4 | 4 | Fraction of a master unit carried from the video clock division, in 1/clock units |
| 8 | 8 | Time that line began at |
| 16 | 8 | Time of the next raster event (a field's end or an interrupt line); 0 when the state has no raster |
| 24 | 4 | Bit 0: a field has ended and its frame is still owed to the frontend. Bit 1: a field has ended and the game's next VI_CTRL write, or else the next field's end, presents its frame (ADR-0042; 0 in states from before it, whose frame was presented at the field's end). Bits 10:8: the field's place in the five-field leap pattern. Bits 27:16: lines of fields cut short, since the last field's end, by switching the VI off and on (0 in older states) |

The field bit is in the body, as before; the body's next-VI and VI period
slots are the main line's and unused with device time. The VI event in the
queue section fires at the next raster event, or at once when a frame is
owed. A write to Count moves none of these times.

A state without a raster (no `PRVT`, a version this core does not know, or a
next raster event at time 0, which is what a core without device time
writes) loaded with device time starts a field at its pending VI event. The
body's field bit is then the field that event ends, so an interlaced picture
(VI_STATUS bit 6) starts the other one.
(`PRVI` is the renderer's scanout state.)

## `PRAI` version 1: AI buffers

Written in every state, 24 payload bytes, little-endian:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | RDRAM address of the buffer in progress |
| 4 | 4 | RDRAM address of the buffer waiting behind it |
| 8 | 8 | Machine time the buffer in progress ends at; 0 when no buffer has run yet |
| 16 | 4 | Fraction of a master unit carried from one buffer's duration to the next, in 1/video-clock units |
| 20 | 4 | Bit 0: the last buffer ended on an 8 KiB boundary, so the next starts 8 KiB further on. Bit 1: the end time and bit 0 are current; without it (0.4.0 and older) bit 0 follows from the last buffer when the AI is idle, and is 0 while one plays. Bits 8 to 11, not about sound: the motor of the Rumble Pak in port 1 to 4 runs (`PRSI`, which has the paks, is full); 0 in older states, and older cores ignore them |

The body holds the two buffers' lengths and durations and AI_STATUS's busy
and full bits. The duration of the buffer in progress is in master units. (Cores
that raised the AI interrupt at the end of a buffer, before the end time was
kept in every mode, wrote it in Count, with an end time of 0.) The body has no
slot for the addresses, so a load takes both from this chunk, with or without device time.
(Before 2026-12-16 a core without device time ignored them and reloaded both
from AI_DRAM_ADDR, which with two buffers queued is the waiting buffer's: the
rest of the buffer playing was never handed over and the waiting one was
handed over twice.)

A state without `PRAI`, or with a version this core does not know, loads
with the addresses from AI_DRAM_ADDR, and otherwise like one without bit 1.

Without bit 1 the state was saved by a core that raised the AI interrupt at the
end of a buffer (0.4.0 and earlier). Unless its AI development switch was on, such
a core kept no end time, and before 0.4.0 no carry, but saved again what it had
loaded, so both can be left over from any earlier buffer.

- The saved carry counts only when the AI is idle and the last buffer had no
  samples. With the AI idle it otherwise follows from the last buffer: set when
  that one ended on an 8 KiB boundary. While a buffer plays there is none; that
  buffer's own end decides about the next.
- The end time counts only when it is that of the pending AI event. Otherwise
  the buffer in flight ends at that event and its duration is converted from
  Count. When no buffer waits behind it the load then makes the AI interrupt
  pending: the core that saved it still owed one at the buffer's end, and this
  core gives them at the start.
- Twisted Edge (cartridge ID `NSB`) only: those cores gave each of its buffers
  the address of the first one. When the waiting buffer has the address of the
  one in progress, and that one ends on an 8 KiB boundary, the load takes 8 KiB
  off the waiting address, which is what the game had written; the carry adds
  them again. In other games two equal addresses are left alone: 8 KiB buffers
  that follow each other have them.

## `PRPL` version 1: cartridge load in progress

Written in every state, 20 payload bytes, little-endian. All 0 when no load from ROM
is in progress, or without device time:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | PI address the next block is read from |
| 4 | 4 | RDRAM address it lands at |
| 8 | 4 | Bits 24:0: bytes still to come, 0 when there is no load. Bit 31: the next block is the load's first, which has rules of its own for a misaligned address (`pi_controller.c`) |
| 12 | 8 | Machine time the next piece lands |

The body's RDRAM holds what has landed. Its PI address registers hold the values they
have after the load; a read during the load gives this chunk's. The next piece lands at
the PI event in the queue section. A state loaded without device time gets all of the
rest at that event, and the load is over.

A state without `PRPL`, or with a version this core does not know, loads with nothing
to come: the cores before it moved a load's bytes when it was requested. They skip the
chunk, so a load in progress in a newer state never completes its bytes there.

## `PRSP` version 1: RSP state

Written in every state (so two identical moments give identical files), 712
payload bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | core flags (`rsp_task_locked`): bit 0, the core holds a task that yielded; bits 0 and 1, one that used up its budget and goes on at the pending SP event. Earlier versions wrote and read bit 0 only |
| 4 | 4 | SP_STATUS timeout: MFC0 SP_STATUS reads after which a polling task yields to the CPU (0x7FFF until the first yield the plugin cannot explain, 16 afterwards) |
| 8 | 4 | branch target (see pending branch) |
| 12 | 1 | pending branch: the instruction at SP_PC is a taken branch's delay slot. Always 0 in version 1 |
| 13 | 1 | DP flag: VRCPH/VRSQH armed a double-precision VRCPL/VRSQL |
| 14 | 2 | divide input, upper half (latched by VRCPH/VRSQH) |
| 16 | 2 | divide output, upper half (of the last VRCP/VRSQ family result) |
| 18 | 2 | VCO, as CFC2 reads it |
| 20 | 2 | VCC |
| 22 | 2 | VCE (architecturally 8 bits; paraLLEl-RSP stores its CFC2 value) |
| 24 | 128 | scalar registers r0-r31 (r0 is 0) |
| 152 | 512 | vector registers v0-v31, eight 16-bit elements each, element 0 first |
| 664 | 48 | accumulator: bits 47:32, then 31:16, then 15:0, eight elements each |

The register state is RSP-neutral: CXD4 and paraLLEl-RSP both write and read
it (`rsp/rsp_state.h`), so a state saved under one continues under the other.
SP_PC, SP_STATUS, the DMA registers, DMEM and IMEM are in the fixed body.

Not stored, because it is rebuilt or reset: the plugins' per-call MFC0
counters (cleared at every task entry), CXD4's decode cache and paraLLEl-RSP's
JIT blocks (both validated against IMEM), and the RSP-internal scratch
copies.

Both plugins return from a task with any branch already taken into SP_PC
(CXD4 executes a delay slot after moving PC to the target; paraLLEl-RSP's JIT
resolves a latent delay slot on every exit), so version 1 writers never set
the pending-branch byte. If a plugin cannot describe its state exactly, the
save fails instead of writing something inexact; a reader treats a chunk with
a pending branch as one it does not understand.

A state without `PRSP` (saved before it existed) loads with the task lock
dropped and the power-on register file and timeout. Up to 0.2.0 it kept the live
plugin registers, so one file could run differently after each load, depending on
what the RSP had run before; states of Ocarina of Time did.
At power-on (and hard reset) both plugins return to the power-on register file
and timeout, so a reset or a second game in one process starts as a fresh
process does.

## `PRVI` version 1: VI scanout state

Written when ParaLLEl-RDP is the renderer, after `PRSP`, 12 payload bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | frame count: VI frames with a non-zero origin scanned out so far; the next drawn frame's gamma-dither noise seed |
| 4 | 4 | frame count of the last drawn frame (an invalid frame shows it again while fewer than four frames have counted since) |
| 8 | 4 | flags: bit 0, the previous frame with a non-zero origin was blank (TYPE 0); other bits 0 |

The gamma-dither noise (VI_CTRL bit 2) is a hash of the pixel position and
the frame count. On hardware the noise is free-running, so the count is this
renderer's model of it, and like other machine state it continues across a
save and load: the first frame after a load is dithered as the saving run's
next frame was. The RDP's own noise (combiner noise input, noise RGB and alpha
dither, alpha-compare threshold) is seeded by the primitive count in `PRDP`.

Not stored: the previous presented image, which a scanout blends into pixels
the current frame does not cover (interlaced frames, borders) and shows again
over up to two invalid frames. Loading drops it, in a fresh process as in the
saving one, so the first frame after a load can differ from the saving run
there and only there.

Not stored either: the field-0 VI registers an interlaced mode at 2x and above
is scanned from (a field-1 scanout of the same buffer is drawn with the
preceding field-0 scanout's registers). They are rebuilt on load from the
state's VI registers, which are those of the saving run's last scanout, so the
scanouts after a load match the saving run's.

A state without `PRVI` (saved before it existed, or without ParaLLEl-RDP), or
with a `PRVI` version or flag this core does not know, loads with the values a
freshly started renderer has: frame count 0, last drawn frame 0, previous
frame not blank. Those are also the values a fresh process has when it loads
a state after one power-on frame, as the scenario runner does, since VI_ORIGIN
is still 0 then.

A hard reset returns them, the `PRDP` primitive count and the rest of the
renderer's machine state (RDP registers, TMEM, hidden RDRAM bits, the upscaled
copies of RDRAM, the previous presented image) to a fresh renderer's values, as
the rest of the machine returns to power-on; a renderer restart (frontend video
reinitialisation) also starts them from 0.

## `PRDC` version 1: DP command ingest

Written when ParaLLEl-RDP is the renderer, after `PRVI`, 176 payload bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | `cmd_cur`: doubleword position of the first pending word in the ingest buffer |
| 4 | 4 | `cmd_ptr`: position after the last |
| 8 | 168 | the pending doublewords as read (two `u32` each), zero-padded |

A `DPC_END` write hands the renderer every complete command up to `DPC_END` at
once, inside the write, or inside the write that ends the freeze if the DP is
frozen; what is left is the start of a command whose remaining words a later
`DPC_END` write will deliver. Commands behind a freeze are still in RDRAM or
DMEM, and the DPC registers in the body say where. If a second list waits
behind the first, the body's `DPC_STATUS` word has the first one's end address
shifted left by 8, above the register's 11 bits; otherwise those bits are zero.
Version 0.4.0 and older do not know those bits, nor at full speed a list that
waits: a state saved with commands behind a freeze is not supported there.
They leave the bits in the states they save after it; a load drops
`DMA_BUSY` without `FREEZE`, and `END_VALID` and the address without `FREEZE`
and `START_VALID`, which mark no list that waits.
The longest command (shaded, textured, Z-buffered triangle) is 22 doublewords,
and the ingest consumes every complete command, so at most 21 are pending; the
writer refuses (the save fails) and the reader ignores a payload with more, or
with positions past the 32768-doubleword buffer. The positions are kept
because the ingest drops a list that would run past the end of its buffer.
Nothing else waits between a `DPC_END` write and the renderer: the renderer's
command ring and queued work are drained by the save's renderer sync.

A state without `PRDC` loads with nothing pending.

## `PRCT` version 1: the CPU cost model

Written only while the CPU cost model is on, by the accurate-timing option or
the switch `PARALLEL_N64_CPU_TIME`
([CPU_TIMING_INSTRUMENT.md](CPU_TIMING_INSTRUMENT.md)), as the last chunk before `PRIQ`: the state of the VR4300 cost model, which then
decides how many cycles each instruction takes. 4,688 payload bytes, 4,700
with the header; integers are little-endian.

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | digest of the parameter values the saving core ran with: 32-bit FNV-1a over each value as four little-endian bytes, in the order of `CPU_TIME_PARAMETERS` |
| 4 | 4 | flags. bit 0: one PClock is charged that Count has not received. bit 1: the fetch line is valid. bit 2: that line is cached. bit 3: the previous instruction stored into the data cache. bit 4: the previous instruction was a likely branch. bit 5: which micro-TLB entry is replaced next |
| 8 | 4 | address of the previous instruction |
| 12 | 4 | the instruction cache line the last fetch came from, as its address >> 5; 0 unless valid |
| 16 | 4 | PClock each fetch from that line costs when it is uncached; 0 unless valid |
| 20 | 8 | the instruction micro-TLB: two virtual page numbers, `0xFFFFFFFF` for an empty entry |
| 28 | 1 | general register the previous instruction loaded; 0 for none |
| 29 | 1 | floating-point register it loaded; `0xFF` for none |
| 30 | 1 | floating-point register it computed; `0xFF` for none |
| 31 | 1 | writes in the write buffer, 0 to 4 |
| 32 | 32 | four `u64`: PClock from the save until each buffered write leaves the bus, oldest first; unused entries are zero |
| 64 | 16 | zero |
| 80 | 2,048 | instruction cache tags, 512 `u32`: physical page number << 1, bit 0 valid |
| 2,128 | 2,048 | data cache tags, the same |
| 4,176 | 512 | data cache dirty bits, one byte per line, 0 or 1 |

Only tags are kept, as the model keeps no cache contents. Its session totals
are not machine state and are not stored. Model time is stored relative to the
save, so equal machine states give equal bytes.

A state without `PRCT` (made with the switch off, or by a core before the
chunk) loads with the model as at power-on: every cache line invalid, an empty
write buffer and pipeline. With the switch off the chunk is neither written nor
read: a state is byte for byte what it was before the chunk existed, and a
state that has the chunk loads, skipping it. A state whose digest differs from
this core's loads, continues with this core's values and logs a warning. The
chunk's presence is decided at content load, so `retro_serialize_size` stays
constant for the session.

## `PRRB` version 2: the RDRAM bus

Written after `PRCT`, with the CPU cost model or the RSP time slice on
(`ri/rdram_bus.h`): payload length 64, little-endian. Three `i64` in master clock
units, 0 when no RSP DMA is under way for the RSP: where its packets are counted
from; when `DMA_BUSY` clears; and when `DMA_FULL` clears, 0 as well when none
waits behind it. They count from one Count before the clocks the RSP has yet to
run (`PRTS`), or from now when it is halted. Then `u32` the DMA's RDRAM address, `u32` a half PClock left
over (0 or 1), and 16 `u16`, the open row in each megabyte: its number plus one,
0 for not known. Without the chunk the bus is at rest and no row is open. No
release wrote version 1, which had no `DMA_FULL`; it is skipped.

## `PRTP` version 1: the Transfer Pak

Written only when content was loaded with a Game Boy cartridge. 12 payload
bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 1 | the pak is on |
| 1 | 1 | the 16 KiB of the cartridge its window shows, 0 to 3 |
| 2 | 1 | the cartridge is on |
| 3 | 1 | how far the cartridge's reset has come, as the status register gives it |
| 4 | 2 | the mapper's ROM bank, little-endian |
| 6 | 1 | the mapper's RAM bank or, for MBC3, clock register |
| 7 | 1 | the cartridge's RAM is unlocked |
| 8 | 1 | MBC1's banking mode; MBC3: 1 if the last write to the latch was 0; HuC1 and HuC3: what 0xA000 shows |
| 9 | 3 | zero |

The cartridge's RAM and MBC3's clock are its save and, like the N64 cartridge's, is not in the
state. A state without the chunk loads with the pak off.

## `PRDD` version 1: the 64DD

Written only when content was loaded with a 64DD disk. 336 payload bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 76 | the drive's 19 registers from 0x05000500 up, 4 bytes each, little-endian |
| 76 | 1 | the track's block a transfer is in, 0 or 1 |
| 77 | 1 | the transfer reads the disk (0: writes) |
| 78 | 1 | the program holds the transfer's reset bit |
| 79 | 1 | zero |
| 80 | 256 | the sector buffer, as the core holds it |

The disk's contents are its save and not in the state. A state without the
chunk leaves the drive as it is, so one made during a transfer does not resume it.

## `PRHR` version 1: hidden RDRAM

Written when ParaLLEl-RDP is the renderer, after `PRDC`: RDRAM's hidden
("ninth") bits, which the RDP writes with coverage (or 3, or a copy of the
low colour bit) and reads when it blends over memory and the VI reads for
anti-aliasing. Two bits per 16-bit halfword (the hidden bits of its two
bytes), four halfwords per byte, halfword 0 in bits 1:0, for the configured
RDRAM: 1 MiB (1,048,576 bytes) for 8 MiB, 512 KiB for 4 MiB. A reader accepts
a payload of up to 1 MiB; halfwords it does not cover (a 4 MiB state loaded
with 8 MiB) become 3.

A state without `PRHR` loads with hidden RDRAM all 3s, what it is at power-on
and in a fresh process. The upscaled copies of hidden RDRAM are not stored
(ADR-0019: derived display state). The CPU does not write hidden bits in this
core (on hardware its writes do, as ares models); a state carries what the RDP
left.

Saving reads the hidden bits back from the GPU (a 4 MiB copy and a fence
wait, then packing), unless the renderer has made no submission that can write
them since the last readback or load, in which case that copy is reused;
loading uploads them. With `PARALLEL_N64_SAVE_TIMING=1`
the core times each step and the whole `retro_serialize`/`retro_unserialize`
call and logs, when the renderer shuts down, one line per step:
`Savestate timing: <step> count=N median_us=M max_us=X` (steps: `save_call`,
`sync`, `hidden_save_drain`, `hidden_save_copy`, `hidden_save_pack`,
`load_call`, `hidden_load_drain`, `hidden_load_unpack`, `hidden_load_upload`,
`hidden_save_cached`), and `Savestate timing: hidden_save_readback hits=H
misses=M` for the reuse.
Off by default; it changes nothing else.

`tools/savestate_bridge.py inspect` reports every trailer (for `PRHR`, its size
and how many halfwords have hidden bits other than 3), `dump-hidden` writes
the packed `PRHR` payload to a file, and conversion to mupen64plus-next drops
the trailers.

### Experimental RSP slice timing

With the RSP time slice (`PARALLEL_N64_RSP_TIMESLICE=1`, or PI device
time, which forces it on) on either LLE RSP, a 24-byte
`PRTS` chunk follows `PRSP`. Its little-endian version is 1 and its
payload length is 12. The three u32 fields are elapsed Count since the
last synchronization, unspent shared clock ticks (0–2), and a graphics
task flag. Idle states write three zeros. A live task has event type
0x1000 in the existing queue, at the Count of its next slice. In a title
whose graphics tasks have a minimum time (`rdp_graphics_task_started`) the
queue can also hold event type 0x2000: the earliest Count of the running
graphics task's DP interrupt. A core without that event type does not
understand it. The task's PC,
register file and any pending delay-slot target are in the existing
fixed layout and PRSP. Legacy mode cannot resume a live slice. A
legacy polling yield imported into slice mode resumes at its saved PC.
With slice mode disabled the writer emits the previous format.

With RSP pipeline stall timing (on with the time slice unless
`PARALLEL_N64_RSP_STALLS=0`, and always with PI device time) the chunk is
52 bytes: version 2, payload
length 40. The same three fields are followed by the 28-byte pipeline
history that decides how long the next RSP instructions wait: two u32
masks of the scalar registers loaded one and two RSP clocks before the
state, three u32 masks of the vector registers written one, two and three
clocks before it, then one byte each for a load-class instruction issued
one clock before, one issued two clocks before, the next instruction
issuing alone, a taken branch's extra clock still to pass, and the
instruction at the saved PC having issued together with the one before it;
three zero bytes follow. A halted RSP writes the history it stopped with.
Version 1 chunks load with an idle pipeline. Without stall timing a version
2 chunk loads by its first three fields.

## `PRRG` version 1: RDP registers and TMEM

Written when ParaLLEl-RDP is the renderer, after `PRSP` (and `PRTS`). A display
list can use registers and textures an earlier one set, and with the RSP time
slice a list can span the save. Up to 0.4.0 only states with the time slice had
it. A state without it, or without its mark (the last slot), loaded at full speed
keeps the registers and TMEM of the session. With the time slice on, one without
it loads the power-on ones. The 5,120-byte
payload has 1,024 bytes of register slots, followed by the 4,096 bytes of TMEM read
back after draining the renderer. Each used slot is a little-endian u32.
In order, the fields are scissor (4 slots), combiner inputs (16), raster
flags/dither/texture size/format (4), two blend cycles (8), blend flags
and coverage/Z modes (3), texture image (4), framebuffer (5), color and
depth constants (10), conversion factors (6), RGB key components (9),
and eight tile size/metadata records (14 slots per tile). The last slot is 1
when a renderer gave the registers; it is 0 in states of 0.4.0 and older, and in
one saved while no renderer ran, whose registers may be all zero. The other
unused slots are zero. Renderer streams and Vulkan resource handles are reconstructed or
derived. This chunk adds 5,132 bytes including its header.

A state without `PRRG`, loaded before the game has set a scissor, gets the picture
its VI registers show (`rdp_load_scissor.hpp`). So does one whose `PRRG` holds the
empty scissor a renderer starts with, unless it has the mark: then the game had
set none yet.

## `PRTL` version 1: which texture loads TMEM came from

Written with `PRRG`, after it. A texture pack's images are found by the texels a
load read from RDRAM, which TMEM alone does not name. The 1,280-byte payload has
40 records of 32 bytes: one for each tile, then up to 32 loads still whole in
TMEM, oldest first. Unused records are zero. A record is eight little-endian
u32:

| Word | Contents |
|---:|---|
| 0 | RDRAM address of the texture image |
| 1 | Image width (15:0), load command (19:16: 0 LoadTile, 1 LoadTlut, 2 LoadBlock), image format (23:20), image texel size (31:24) |
| 2 | SL (15:0), SH (31:16) |
| 3 | TL (15:0), TH or LoadBlock's dT (31:16) |
| 4 | The load's tile descriptor: TMEM offset (15:0) and line (31:16) in bytes |
| 5 | Its format (3:0), texel size (7:4) and palette (15:8); bit 16: the record is used; bit 17, tiles only: the tile was at this offset when the load was made |
| 6 | Of a load done in parts: where this part's rows begin, in bytes of TMEM |
| 7 | Texels from one row to the next in RDRAM |

The records are kept with and without a pack, so a pack does not change a state.
After a load each tile's image is looked up again, if RDRAM still holds the
texels that are in TMEM. Else, and for a state without this chunk, the tile
draws the game's own texture until its next texture load. This chunk adds 1,292
bytes including its header.

## `PRAT` version 1: the accurate-timing option

Written only while the core option `parallel-n64-accurate-timing` is on,
after `PRTS` and `PRRG`: 16 bytes, `"PRAT"`, version 1, payload length 4,
and the device-time members the option adds as a little-endian `u32` (27: 1, PI
device time, 2, SI time, 8, VI time, and 16, RDP time; cores before SI time wrote 25, before VI time 17, and before RDP time 1. The option also turns on the RSP time slice and stall timing,
which `PRTS` version 2 carries.) A state made with the option off has no
`PRAT` and is byte for byte the state of a core without the option. A load
compares the chunk with the running setting and never changes the setting.
When they differ the core logs one warning line naming both and loads, or,
for a state made with the option loaded with it off while an RSP time slice
is due, logs why it refuses. Either way it also shows the player a sentence
on screen. Cores from before the chunk skip it by its length.

## `PRDT` version 3: RDP work in progress

Written while RDP time is modelled ([RDP_TIME.md](RDP_TIME.md)), after `PRAT`.
That is so at N64 speed, and at full speed for the titles of
`lut_full_speed_rdp_time_id` (ADR-0026, 2026-12-25); content load decides it:
124 bytes, `"PRDT"`, version 3, payload length 112, all little-endian. Six `u32`
command words the cost of later commands depends on: both words of the last
Set Other Modes and Set Scissor, and the first word of the last Set Color Image
and Set Texture Image. Then a `u32` cost not yet turned into time, in 1/256 RCP
cycles; a `u32` that is 1 if commands were accepted after the last Sync Full;
and three `i64` master times (`PRMC`): when the accepted work is finished, when
a second Sync Full is due behind the one the queue's DP event stands for (0 for
none), and up to when the busy counters are counted; then a `u32`, the load
cycles not yet in `DPC_TMEM_BUSY`; two `u32`, the addresses of the colour and the depth image. Version 2 adds an
`i64` master time, when the work before the queued DP event is finished; two
`u64`, the cost of the work since the RDP last idled and how much longer it
would take with the bus taken all that time, both in 1/256 RCP cycles; and two
`u32`, the second of these for the cost not yet turned into time, and the delay
below one cycle not yet added. Version 3 adds a `u64` and a `u32`, the same as the
second `u64` and the first `u32` of version 2 if it is the CPU that takes the bus,
a short access at a time. An older version loads with what it lacks zero: the
work in progress then ends when it did, in version 2 unless the RSP takes the bus. A state without the chunk loads with no work in progress. A core
with RDP time off skips it and delivers a queued DP event at its Count.

## `PRDZ` version 1: roughly what the depth image holds

Written at N64 speed, after `PRDT`: which pixels fail the depth test changes how
long a drawing takes ([RDP_TIME.md](RDP_TIME.md), "Pixels that fail the depth
test"). 23,068 bytes, `"PRDZ"`, version 1, payload length 23,056, all
little-endian. Four `u32`: the address of the depth image the rest is of, the
last Set Fill Color, and the Z and the delta Z of the last Set Primitive Depth.
Then 144 rows of 80 `u16`, one for every 8 pixels of 4 lines: 14 bits, as the RDP
writes a depth, 0x3fff for far away or not known. A state without the chunk, or
with one that this core does not know, loads with nothing in the depth image:
every pixel passes until the game clears it, which it does for the next picture.
