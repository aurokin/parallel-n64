# ADR-0039: Remove the x86-64 dynamic recompiler

- Status: Accepted
- Date: 2026-12-22

## Context

[ADR-0028](0028-one-machine-two-outputs.md) decision 7 ends with two CPU
engines and deletes the hacktarux recompiler. [ADR-0032](0032-block-jit-is-the-default-cpu-engine.md)
made the block JIT the default on every platform that is built and tested with
hacktarux, and left the recompiler selectable until a later decision.

Who still needed it:

| Build | Ran hacktarux | Without it |
|---|---|---|
| x86-64 Linux, x86-64 Windows | as the non-default `dynamic_recompiler` | block JIT, already the default |
| x86-64 macOS, x86-64 Android | as the default | cached interpreter (no block JIT backend is built there) |
| 32-bit x86 | no ([ADR-0030](0030-drop-the-32-bit-x86-recompiler.md)) | cached interpreter, unchanged |
| AArch64 Linux, Android arm64-v8a | no: `new_dynarec` | unchanged |

The exactness reference is the pure interpreter, not the recompiler. The
recompiler was the less exact engine: it diverged from the reference where the
block JIT does not.

## Decision

1. **`hacktarux_dynarec/` is removed**, with what only it used: the decoder's
   code generators and register cache, the x86 rounding and inline-FPU state,
   the inline RDRAM store masks and guard tags, and the build switches
   `DYNAREC_CHECK_BASE_SIGN_EXTENSION` and `DYNAREC_FPU_INLINE`. `recomp.c`
   stays as the cached interpreter's decoder.
2. **`DYNAREC` is gone as a macro; `NEW_DYNAREC` names the one dynamic
   recompiler left.** Asking the Makefile for `WITH_DYNAREC` on anything but
   AArch64 is an error.
3. **A stored `dynamic_recompiler` setting runs the build's default engine**
   where there is no such recompiler (`r4300_emumode_available`): the block
   JIT on x86-64 Linux and Windows. The option no longer lists the value there.
4. **RSP idle batching moves to the block JIT.** Under RSP time-slicing, a CPU
   idle loop lets the RSP run several slices at once. Only the recompiler did
   this; the block JIT now does, under the same conditions, except when the
   CPU time model drives the clock.
5. **AArch64's `new_dynarec` stays for now.** It is the only recompiler
   Android arm64-v8a has. The block JIT's AArch64 backend is the default on
   Linux ([ADR-0032](0032-block-jit-is-the-default-cpu-engine.md)), but it has
   not been built for Android, where executable memory is allocated under other
   rules.
   Removing `new_dynarec` first would leave those builds on an interpreter.

## Consequences

- x86-64 macOS and Android are slower: they run the cached interpreter.
  Neither is a release target or covered by a gate. Building `bjit_x64.cpp`
  there would give them the block JIT; that needs a host to test on.
- Savestates are unaffected. Every engine already writes the same format, and
  states saved under the recompiler load as before.
- Frame rates and conformance results recorded under `dynamic_recompiler`
  on x86-64 cannot be reproduced on later cores. The tools still accept the
  name, for AArch64 builds and older cores.
- Tests of the recompiler's own code went with it. Tests of emulated behaviour
  that ran on it now run on the interpreters and the block JIT.
- `new_dynarec` can go once the block JIT is built for Android and has run on a
  device there.

## Amendment: ARM Linux without `new_dynarec` (2026-12-24)

AArch64 Linux no longer builds `new_dynarec`. On a real ARM processor it crashed
in 56 of 522 runs of the public CPU and RDP test ROMs (261 ROMs at both speeds)
and gave wrong DADD and divide results in 10 more. The block JIT, the default
there, ended all 522 in the same state, RDRAM and picture as the pure
interpreter and as x86-64. A stored `dynamic_recompiler` setting runs the block
JIT (decision 3).

## Amendment: the block JIT on Android (2026-12-24)

Android's 64-bit builds have the block JIT and default to it. CI builds the CPU
tests with the NDK and Android's C library and runs them on Linux on both
processors. That does not show that Android lets an app use the JIT's
executable memory. Until the block JIT has run on a device, arm64-v8a keeps
`new_dynarec` as a choice beside it.
