# Savestate trailers

A ParaLLEish savestate is the Mupen64Plus `M64+SAVE` layout (version
`0x00010000`): a fixed-length body written by
`mupen64plus-core/src/main/savestates.c`, then the event queue as
`(type, count)` pairs ended by `0xFFFFFFFF`. Everything after that terminator
is a trailer. Readers that do not know a trailer ignore it, so older cores load
newer states and newer cores load older ones. All trailer fields are
little-endian on every host.

## Order

1. `PRDP`, when ParaLLEl-RDP is the renderer: 12 bytes, `"PRDP"`, version 1,
   the RDP's running primitive count that seeds its noise. It has no length
   field; a reader recognises it by tag and version.
2. Self-describing chunks: a 4-byte tag, a `u32` version, a `u32` payload
   length, then the payload. A reader skips chunks it does not know, or does
   not know the version of, by their length. Currently there is one.

## `PRSP` version 1: RSP state

Written in every state (so two identical moments give identical files), 716
payload bytes:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | core flags: bit 0, the core holds a yielded task (`rsp_task_locked`) |
| 4 | 4 | content: bit 0, the register file below is present (0 under the HLE RSP, which has none; the rest is then zero) |
| 8 | 4 | SP_STATUS timeout: MFC0 SP_STATUS reads after which a polling task yields to the CPU (0x7FFF until the first yield the plugin cannot explain, 16 afterwards) |
| 12 | 4 | branch target (see pending branch) |
| 16 | 1 | pending branch: the instruction at SP_PC is a taken branch's delay slot. Always 0 in version 1 |
| 17 | 1 | DP flag: VRCPH/VRSQH armed a double-precision VRCPL/VRSQL |
| 18 | 2 | divide input, upper half (latched by VRCPH/VRSQH) |
| 20 | 2 | divide output, upper half (of the last VRCP/VRSQ family result) |
| 22 | 2 | VCO, as CFC2 reads it |
| 24 | 2 | VCC |
| 26 | 2 | VCE (architecturally 8 bits; paraLLEl-RSP stores its CFC2 value) |
| 28 | 128 | scalar registers r0-r31 (r0 is 0) |
| 156 | 512 | vector registers v0-v31, eight 16-bit elements each, element 0 first |
| 668 | 48 | accumulator: bits 47:32, then 31:16, then 15:0, eight elements each |

The register state is RSP-neutral: CXD4 and paraLLEl-RSP both write and read
it (`rsp/rsp_state.h`), so a state saved under one continues under the other.
SP_PC, SP_STATUS, the DMA registers, DMEM and IMEM are in the fixed body.

Not stored, because it is rebuilt or reset: the plugins' per-call MFC0
counters (cleared at every task entry), CXD4's decode cache and paraLLEl-RSP's
JIT blocks (both validated against IMEM), and the RSP-internal scratch
copies. The HLE RSP's audio-list state is process memory and is not covered.

Both plugins return from a task with any branch already taken into SP_PC
(CXD4 executes a delay slot after moving PC to the target; paraLLEl-RSP's JIT
resolves a latent delay slot on every exit), so version 1 writers never set
the pending-branch byte. If a plugin cannot describe its state exactly, the
save fails instead of writing something inexact; a reader treats a chunk with
a pending branch as one it does not understand.

A state without `PRSP` (saved before it existed) loads as such states always
have: the task lock is dropped and the live plugin registers are kept.
At power-on (and hard reset) both plugins return to the power-on register file
and timeout, so a reset or a second game in one process starts as a fresh
process does.

`tools/savestate_bridge.py inspect` reports both trailers; conversion to
mupen64plus-next drops them.
