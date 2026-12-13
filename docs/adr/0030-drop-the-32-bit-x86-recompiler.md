# ADR-0030: Drop the 32-bit x86 recompiler

- Status: Accepted
- Date: 2026-12-13

## Context

The hacktarux recompiler had two back ends: x86-64, and 32-bit x86, which the
Makefile selected for `ARCH=i386` and `ARCH=i686` (`WITH_DYNAREC=x86`). The
32-bit one:

- has no known users;
- is not built or tested anywhere: no gate, test profile or release target
  covers an i686 build;
- has fallen behind the x86-64 back end. It lacks the MI repeat-mode gate on
  inline RDRAM stores (`mi_repeat_mode_changed`): with repeat mode set, a
  kseg1 RDRAM store could take its inline path and skip the repeat;
- has no place in the end state of
  [ADR-0028](0028-one-machine-two-outputs.md) decision 7: two CPU engines, the
  pure interpreter and one block recompiler for x86-64 and AArch64.

## Decision

1. **The 32-bit x86 back end is removed.** The `#else` branches of the
   `__x86_64__` conditionals in `hacktarux_dynarec/`, the emitter helpers
   only they used, and the build's `WITH_DYNAREC=x86` selection go. The one
   exception is `assemble_struct.h`, whose non-x86-64 size belongs to a
   structure that every build uses. Asking
   for it (`WITH_DYNAREC=x86`, `i386` or `i686`) stops the Makefile build with
   an error, and the recompiler's source refuses to compile for anything but
   x86-64.
2. **32-bit x86 builds run the cached interpreter.** `make ARCH=i686` (or
   `i386`) builds without `DYNAREC`, as other targets without a recompiler
   do: the CPU Core option offers `cached_interpreter` and `pure_interpreter`
   only, and a stored `dynamic_recompiler` setting starts the cached
   interpreter. These builds keep the SSE2 baseline the removed recompiler
   required (`-msse2`, `ARCH_MIN_SSE2`), so CXD4's vector paths and the FPU's
   host rounding are unchanged. The Android `x86` ABI, which set a
   placeholder recompiler, also runs the cached interpreter.
3. **x86-64 is unaffected.** Its recompiler stays in place until the block
   recompiler of ADR-0028 replaces it. Every removed line was outside the
   x86-64 preprocessor branch: an x86-64 build is byte-identical before and
   after this change.

## Consequences

- An i686 build is correct but slower than the recompiler it replaces. Both
  interpreters honour MI repeat mode, so i686 gains behaviour the 32-bit
  recompiler lacked.
- When ADR-0028 deletes the cached interpreter, 32-bit x86 runs the pure
  interpreter; the block recompiler does not target it.
- The i686 build remains untested by any gate, as before.
