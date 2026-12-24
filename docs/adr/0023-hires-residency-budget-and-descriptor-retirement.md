# ADR-0023: Hi-res residency budget and descriptor retirement

- Status: Accepted, amended (implementation; runtime pressure qualification pending)
- Date: 2026-10-30; loading amendment 2026-12-11

## Decision

Hi-res loading stays synchronous. Admission uses the selected metadata's full
RGBA8 mip-chain size before decode. A fixed-capacity LRU slot table accounts
reservations and resident images; decode or upload failure releases its slot and
bytes and suppresses retries for that key until provider change. Admission
preflights all victims, so insufficient retired memory leaves residency unchanged.
Slot zero remains the white fallback; capacity is the minimum of entry count
plus one, the device's update-after-bind sampled-image limit, and 65,536.
The variable sampled-image descriptor layout is clamped to that device limit too.

A slot can be reused only after **eight unused frames**, on every host. Binding
and draw-state copying both touch it. The command ring is flushed and drained
before advancing the frame context, with an assertion that no buffered draw
crosses that boundary. Granite waits frame-context fences before reuse; eight
frames exceed the supported frame-context count plus one. Configurations with
more than seven contexts disable hi-res with a diagnostic, preserving the
constant retirement rule. Image destruction remains deferred by Granite, and
eviction clears any of the eight tile bindings still naming the slot.
At retirement (or after GPU completion during resource clearing), rewrite each
released image's descriptor to the existing fallback before destruction to avoid
dangling views and GPU-assisted validation crashes.

Amendment (2026-12-11): [ADR-0029](0029-presented-pass-work-never-stalls-the-frame.md)
supersedes "Hi-res loading stays synchronous". Decode runs on a worker; `sync`
is one of two wait policies of the same loader and the one regression on-mode
runs pin. Admission is unchanged, but it now reserves a slot and its bytes
before the decode and commits them at upload. A reserved slot counts toward
the budget, is never evicted and is in no descriptor; the eight unused frames
of a loaded image count from its upload. Below, "no background loader" no
longer holds.

Auto memory is half of the largest device-local heap for discrete GPUs
(512 MiB–4 GiB), one quarter for shared GPUs (256 MiB–2 GiB), or one quarter
on Android/iOS (256 MiB–1 GiB). Use `VK_EXT_memory_budget` heapBudget when
available, otherwise heap size. Fix the budget at pack load. The restart option
"Hi-res texture memory" overrides auto; `PARALLEL_RDP_HIRES_GPU_BUDGET_MB`
overrides the option, with zero retaining the test-only unlimited mode.

The GPL frontend reports pack, device, pressure and read-error notifications
once per content load. [ADR-0024](0024-pack-selection-identity.md) owns the
loaded line (pack count, ident and texture count) and missing-pack diagnostics;
this decision supplies the memory-budget suffix and retains the device,
rejection, pressure and read-error rows. Both use the same notification path.
MIT renderer status and periodic/final residency logs contain no libretro
dependency. Regression on-mode runs pin 8 GiB and synchronous loading and
suppress frontend notifications in viewport captures.

## Consequences and verification

Pressure falls back to native art without changing resolution, selectors,
cursors or the native RDRAM pass (ADR-0020). This bounds computed resident image
bytes, not driver allocations or staging memory still awaiting GPU completion.
There is no PHRB change, size reduction, background loader or new runtime dependency.

The first resolved texture now wins even if descriptor loading fails for a
non-budget reason (an indexed asset at upload without a palette, an invalid
sampled identity, or a decode error): CI4-reinterpretation, CI-low32 and entry-CRC
fallbacks are no longer tried, so resolution stays independent of residency and
descriptor availability. The pinned 8 GiB runtime comparison against `a26cd5b3`
will determine whether these fallbacks need restoring.

`emu.unit.hires_residency` covers N64-14's multi-eviction and release-accounting
acceptance, the eight-frame guard, atomic refusal, deterministic order, failed
upload rollback, refusal without decode, capacity and auto-budget clamps.
Runtime qualification remains separate: feature-off and generous-budget parity,
strict RDRAM parity under 64/256 MiB pressure, synchronization validation,
long-session memory/teardown checks and paired throughput measurements.

Pack refusal leaves the compiled shader capability unchanged and initializes a
one-slot fallback pool; allocation failure retains the previous fallback binding.
These Vulkan allocation paths require a runtime smoke: in scratch builds, lower
the accepted frame-context limit and separately inject a pack-pool allocation
failure. Run a few frames with synchronization validation, checking the
unavailable notification and a valid set 3 binding without a crash. No offline
renderer test currently constructs the Vulkan device needed to exercise refusal.

## Amendment (2026-12-24): a smaller copy before no copy

A replacement that does not fit, because the budget is full of images used in
the last eight frames, used to be refused, and the draw showed the game's own
texture. It is now loaded without its largest mip levels when that fits: up to
three levels, never to a short side under 64 texels, and never smaller than the
picture it replaces. Only when no such copy fits is it refused.

A change of scene is not a full budget. The old scene's images hold their room
for eight frames, so a smaller size is chosen only for a key that was refused
through eight frames; an image larger than the whole budget need not wait.
While nothing else loads, a reduced image that is drawn is loaded again at the
largest size that fits without evicting an image used in the last 240 frames, so
looking away and back costs nothing, and that leaves an eighth of the budget
free, so a texture that appears later still finds room. Draws keep the smaller copy until the larger one
is resident; it then ages out like any unused image.

The summary counts `reduced` and `enlarged` loads. The memory message appears
when a scene does not fit, not for a refusal that ends after a change of scene.
With room in the budget nothing changes.
