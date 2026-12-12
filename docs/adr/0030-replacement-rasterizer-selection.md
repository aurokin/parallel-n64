# ADR-0030: Select the replacement rasterizer per tile work list

- Status: Proposed, pending runtime qualification
- Date: 2026-12-12

## Context

Vulkan descriptor indexing determines whether a device can sample replacements.
Using that capability to choose a single rasterizer for the whole session also
puts replacement code on the RDRAM pass and on work that only reads TMEM.
Disabling device features at startup prevents enabling a pack on the same device.

## Decision

Keep the supported Vulkan features available. Use the native rasterizer by
default. On first successful attach, obtain the replacement program and queue
its generic presented-scale pipeline on the existing worker. Specialized
pipelines retain the nonblocking lookup in [ADR-0029](0029-presented-pass-work-never-stalls-the-frame.md).

Tile binning emits one indirect dispatch per cached static raster state. Record
one bit per state when a primitive can sample a GPU-visible replacement or needs
replacement alpha kill. Inspect the same tile snapshot uploaded for the draw,
after lookup, palette and view checks. Include reachable LOD levels because
pixel derivatives are unavailable on the CPU. Clear the bits with the cache.
Only marked dispatches in the separate presented pass use the replacement
program and descriptor set. Both programs mask rectangle marks out of max LOD.
The ubershader retains its native-only behavior.

At startup index configured packages before the first frame as before. For a
live enable, discover and index on a worker and attach the ready provider at a
frame boundary. A live disable detaches after queued work has been submitted.
The outgoing decode worker finishes before the provider is released. Retire
the entire descriptor pool with its images behind Granite's frame fences,
destroying sets before views. No slot from that pool is reused. Eviction
within a live pool retains the eight-frame and fallback rules of
[ADR-0023](0023-hires-residency-budget-and-descriptor-retirement.md).

## Consequences

A mixed list still pays for replacement sampling code on its misses. Splitting
lists by hit would consume additional static state slots and could change flush
boundaries. The existing lists preserve primitive order, noise indices and
render-pass boundaries. The 1x presented copy remains necessary under
[ADR-0020](0020-replacement-stays-out-of-rdram.md), even during a run of misses.

Qualification requires exact capture hashes in each mode, identical machine
state across modes and scales, live device reuse, and paired frame times at
1x and 4x. Check cold first hits and rapid toggles separately.

## Amendment 2026-12-12 — live transitions

Startup may compile the generic replacement pipeline before the first frame.
For a live enable, queue it on the pipeline worker and keep the indexed pack
detached until that exact program and scale are cached. Poll at frame start.
A disable invalidates any in-flight search. A rapid re-enable starts a fresh
search once the obsolete job finishes.

A pause screen can be scanned out again with no intervening draw. At 1x,
switch back to native RDRAM. At higher scales, native words have already lost
subpixel color, coverage and depth. Reserve a second upscaled framebuffer on
attach and copy the current history before the first affected blend. Refuse
attachment if the reservation fails. Share tile binning and miss-only shading.
Redo affected lists with the fast program and original rectangle bounds. Keep
both blend histories current even on subsequent misses, since they may read
different destination pixels. When VI can reuse a previous frame or field,
retain its pack-off result using the same registers and noise frame. On
disable, select the pack-off framebuffer and VI history before the next draw.
Neither history feeds the native pass.

This adds a framebuffer copy at first use, ongoing GPU work and an extra
upscaled allocation (200 MiB at 4x with 8 MiB of RDRAM and 4 MiB hidden).
Measure those costs separately from shader selection. Qualification must
include disable on a retained framebuffer and on an interlaced field, as
well as a cold live enable.
