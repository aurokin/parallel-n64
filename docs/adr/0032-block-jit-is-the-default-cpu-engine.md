# ADR-0032: block_jit is the default CPU engine

- Status: Accepted
- Date: 2026-12-14

## Context

[ADR-0028](0028-one-machine-two-outputs.md) decision 7 names two CPU engines
for the end state: the pure interpreter as the reference, and one portable
block recompiler for x86-64 and AArch64. That recompiler is the block JIT
(`r4300/bjit`). It runs the interpreter's own instructions for everything it
does not do inline, and the differential fuzzer holds it to the interpreter.
Until this record the default engine was the hacktarux dynamic recompiler
where it is built, and the cached interpreter elsewhere.

Evidence weighed for the switch:

- **Speed.** At 1x on one x86-64 host, the block JIT is faster than the
  dynamic recompiler in all 9 frame-rate scenes, with verify on (geomean
  frame time 0.915 of the recompiler's) and off (0.886).
- **Accuracy.** It is exact against the pure interpreter on the y2d2 set,
  where the dynamic recompiler diverged.
- **State.** Its save/load round trip (y2e2, 6 scenarios) reaches the
  uninterrupted run's end state, and the
  [ADR-0019](0019-deterministic-emulation-state-gates.md) repeat holds.
- **Cross targets.** Its AArch64 backend passes the CPU tests and the
  block JIT fuzz gate in a cross-built AArch64 Linux build under qemu-user.
  Its x86-64 backend's Win64 path passes them in a cross-built MinGW-w64
  build under wine. Neither target has been run on hardware.
- **Library.** A sweep of 409 titles on the block JIT had no title worse than
  in the last sweep, which ran an earlier core's dynamic recompiler. Two end
  states moved with the engine
  (Knockout Kings 2000, WWF No Mercy): the block JIT ends in the pure
  interpreter's state there, and the dynamic recompiler does not.

## Decision

1. **The block JIT is the default CPU engine where the build has a backend
   that generates code for the host.**
   - These builds are x86-64 Linux, x86-64 Windows (MinGW-w64) and AArch64
     Linux: the Makefile builds `bjit_x64.cpp` or `bjit_a64.cpp` there and
     sets `BJIT_NATIVE_BACKEND`.
   - AArch64 Linux moved after the others, on 2026-12-22, once its backend had
     passed the CPU tests and the fuzz gate on an AArch64 processor. Until then
     it had only run under qemu-user, which does not model the instruction
     cache. `new_dynarec` stays selectable there as `dynamic_recompiler`.
   - `block_jit` is the default value of the `parallel-n64-cpucore` option.
     It is also the `R4300Emulator` fallback when the frontend gives no
     value. Both come from one place
     (`r4300/bjit/bjit.h`).
   - It runs with verify on, its shipped setting (`bjit_config.verify`;
     `PARALLEL_N64_BJIT_VERIFY` unset).
2. **Every other build keeps its default.** A build without a backend
   compiles `bjit_none.c`, which runs block JIT blocks through the
   interpreter. The other builds keep their old defaults:
   - the dynamic recompiler where one is built (for example armv7, and
     Android, whose `jni/Android.mk` built no backend; since then its 64-bit
     builds have one, see the amendment in
     [ADR-0039](0039-remove-the-x86-64-dynamic-recompiler.md));
   - the cached interpreter first on iOS;
   - the cached interpreter elsewhere (for example i686,
     [ADR-0030](0030-drop-the-32-bit-x86-recompiler.md)).
3. **The option values keep their names.** A saved configuration that names
   an engine (`dynamic_recompiler`, `cached_interpreter`, `pure_interpreter`,
   `block_jit`) keeps running that engine. Only a configuration that never
   chose one moves to the new default.
4. **The hacktarux recompiler stays selectable** as `dynamic_recompiler`
   wherever it is built. Removing it is a later decision, under ADR-0028
   decision 7. (Since taken:
   [ADR-0039](0039-remove-the-x86-64-dynamic-recompiler.md).)
5. **R0: code written by paraLLEl-RDP is left to verify.** No other change
   is made for it. Together with the frontend case below, this gives a
   two-part contract:
   - **Code written into RDRAM by paraLLEl-RDP**, or by the frontend outside
     `retro_cheat_*`, is caught only by the block JIT's verify, which
     compares each block's source with memory before it runs.
     - Frontend writes outside `retro_cheat_*` include RetroArch-handler
       cheats, `WRITE_CORE_MEMORY` and other writes through the
       `RETRO_MEMORY_SYSTEM_RAM` pointer (see `frontend_has_rdram` in
       `libretro.c`).
     - Reported writers already drop cached code: CPU stores, RSP-started SP
       DMA, PI DMA, hard reset, and the frontend's `retro_cheat_*` calls,
       `retro_unserialize` and `retro_reset`.
     - Verify costs about 3% geomean (0.3–10% per scene).
   - **Verify off (`PARALLEL_N64_BJIT_VERIFY=0`) is a test and diagnostic
     setting, not a supported user setting.** With it off, those two
     writers can leave the block JIT running stale code.
6. **Savestates record the event queue's wrap phase for every engine**
   (`PRIQ` version 1, [Savestate Format](../SAVESTATE_FORMAT.md)). This
   landed before the switch, as its prerequisite.

## The wrap-phase finding

Checking the switch's savestates found a defect that the switch would have
made common. It was fixed first.

**The defect:**
- The wrap phase says whether the marker of the last Count wrap has been
  serviced. Only the x86-64 dynamic recompiler recorded it (`PRIQ` 0/1).
- Every other engine, the block JIT among them, recorded "queue again"
  (`PRIQ` 2), or no `PRIQ` on builds without that recompiler.
- Loading such a state queued its events under the *loading* session's
  phase. A session past Count 0x80000000 has phase 0.
- So a state saved just below Count 0x10000000, with a device event due just
  past it, loaded into such a session, put its next VI behind a serviced
  marker. The VI was held for a whole turn of Count: 2^32 Count, about
  92 s of emulated time with no frame.

The dynamic recompiler's own states were exact, which is why its default
never showed the problem. Making a reconstructing engine the default would
have made such states the common case.

| Saver → loader | Before the fix |
|---|---|
| dynarec → block JIT | exact |
| block JIT → block JIT | could hold |
| block JIT → dynarec | could hold |

The y2e2 round trip loads into fresh processes, which have the power-on
phase, so it does not cover this case.

**The fix:**
- Every engine now writes `PRIQ` v1 with its true phase, and reconstructing
  engines queue again *before* writing. The state is therefore an exact
  checkpoint for every engine, and cores that already read `PRIQ` load a
  newer state exactly.
- A state without the phase (`PRIQ` 2, or none) takes the phase the state
  implies:
  - 0 above Count 0x80000000;
  - 1 above 0x10000000;
  - below that, the marker's master time in `PRMC` decides;
  - with nothing to go on, 1.
- A wrong 1 costs at most the marker's place in the queue (a deadline
  ordering). It never holds a VI.
- A unit test loads every form of such a state into a session past a wrap
  (`emu.unit.savestate_wrap_phase`).

## Consequences

- **Lanes that run the core's default now run the block JIT on x86-64.**
  These are the regression runner's scenarios, the library sweep (its
  effective options and config identity change) and the adapters when no
  engine is requested. Expectations recorded under the dynamic recompiler
  are compared against block JIT runs. Every mover must be classified as
  block JIT == pure interpreter.
- **Tools name their engines; none follows the default.** The benchmark's
  `--engines` and the conformance runner's `--cpucore` have no default.
  - A benchmark run of both `block_jit` and `dynamic_recompiler` carries
    their paired cell: the block JIT's frame time relative to the
    recompiler's, per scene and as a geomean. The reference is the 0.915
    geomean above.
  - The conformance ROMs run every engine by name, the block JIT included
    (`block_jit/cxd4`, `block_jit/parallel`). The block JIT is held to the
    pure interpreter: its result for every ROM must equal the pure
    interpreter's in the same RSP and timing (`tools/conformance/engine_parity.py`),
    and a difference blocks until it is explained in
    `tools/conformance/engine_parity.json`. Where the pure interpreter and
    the block JIT agree and the dynamic recompiler does not, that is the
    recompiler's inexactness. Its sub-test expectations are recorded from
    real runs, under the same rule.
- **AArch64 and Win64 coverage is the CPU unit tests and the block JIT fuzz
  gate.** AArch64 Linux runs them on an Arm processor in CI
  (`test-aarch64`), Win64 cross-built under wine. No game lane runs on either
  target, and no frame rate has been measured there. On AArch64 that includes
  the comparison with `new_dynarec`: the switch is for correctness.
- **The default lane of [ADR-0025](0025-tiered-verification-and-state-relations.md)
  is now the block JIT** (amended there).

## Evidence

- The orchestrator's comparison of 2026-12-14: 1x frame rate in 9 scenes,
  y2d2 against the pure interpreter, the y2e2 round trip on 6 scenarios,
  and the ADR-0019 repeat.
- z8b's measurement of verify's cost.
- rdraminv-b, which made RSP-started SP DMA, hard reset and the frontend
  cheat calls invalidate.
- The wrap-phase reproducer and `emu.unit.savestate_wrap_phase`.
- `emu.unit.cpu_core_default.*` and `emu.support.cpu_core_default_contract`
  check which builds get which default.
- The AArch64 (qemu-user) and Win64 (wine) CPU ctest and fuzz gate runs of
  this change.
