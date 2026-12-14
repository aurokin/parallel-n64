# ADR-0031: Select the replacement rasterizer per tile work list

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

A pause screen can be scanned out again with no intervening draw. On disable
discard the previous VI image so neither field blending nor persistence can
show pack pixels. Keep the VI counters and noise sequence. At 1x, drop the
separate presented copy and return to native RDRAM. Above 1x, issue one GPU
refresh on the render queue before the next scanout. Copy native RDRAM into
the existing reference and expand that snapshot and native hidden memory
into every sample plane, including words that match the old reference.
Unchanged native words can still have replaced samples.

Machine state remains exact under [ADR-0020](0020-replacement-stays-out-of-rdram.md).
Presentation of buffers drawn before disable is approximate until redrawn.
Native samples can lose earlier subpixel color, depth and coverage. An invalid
VI input may show a blank frame until a valid scanout. This avoids a second
upscaled history, extra shading and blending, and a second VI result on every
pack frame. The one-time GPU transfer needs no new framebuffer or CPU wait.

Qualification must include disable with framebuffer writes frozen, invalid
VI input and alternating fields. Require no surviving pack art on disable.
Exact same-mode capture checks still apply to sessions without live changes.

## Qualification note 2026-12-13 — live disable above 1x

A live change takes visible effect on the third presented frame in both
directions. Above 1x the first two frames after a disable present buffers
drawn before it. After the refresh they show the native image expanded into
every sample, with no pack art, so they look like a 1x image scaled up. They
are not equal to an always-off capture. From the third frame the output is
byte-identical to always-off. At 1x a disable is exact at once.

A live-toggle check therefore requires off captures to equal always-off from
the first frame drawn after the disable. Earlier off captures must show no
pack art. A first live enable can wait for the cold pipeline compile. No frame
stalls during the wait.

## Qualification note 2026-12-13 — synchronization validation

At 1x, initialize all three presented buffers on the compute queue before
their first use. A graphics fill followed by a graphics barrier can still
race VI extraction on another queue. The wait for extraction runs in the
opposite direction. On reattachment, the frame context waits for its queue
timelines before recycling the previous buffers' memory.

Above 1x, the first disable copy overwrites the reference buffer. Its
reader is the pre-update dispatch, including the one recorded for VI
fetch. Both run on the same compute queue as the copy. The preceding
all-commands to copy barrier orders the read before the overwrite.

Enable shader access tracking when qualifying the toggle. Layer 1.4.363
defaults to ignoring shader accesses, so set
`VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC=true` in addition
to synchronization validation. Check the negative control with a storage
read followed by a copy to the same buffer without a barrier.

Use a synchronization validator that tracks timeline values. In 1.3.275
the submit validator matches signals by semaphore handle alone. A graphics
wait can import an older compute batch and the validator can then report
that batch's accesses as concurrent with a later submission on the same
compute queue. A two-queue test with two successive timeline signals, a
fragment-stage wait for the second and a barrier before a same-queue copy
reproduced this warning. Validation layer 1.4.363 accepted the ordered
case and detected the missing dependency when the barrier was removed.

## Qualification note 2026-12-14 — which gate decides

Two qualification checks failed on their exit code and passed on review.
Both gates were stricter than this ADR, so each check now names the rule
that decides it.

The live-toggle checks, including the frozen-buffer case, are decided by
the rule in the first 2026-12-13 note. An off capture must equal always-off
from the first frame drawn after the disable. Before that frame, a capture
passes if no pack art survives: no 16-pixel tile that the pack changed may
be closer to the pack frame than a quarter of the pack-to-always-off
distance. The live-toggle tool's own byte-identical check compares every
off capture from the disable frame onward. Above 1x it rejects the two
approximate frames this ADR allows, so it is recorded but does not decide.

The synchronization check passes when the changed build adds no hazard
signature that is absent from its references. The references are always-off
runs at 1x and at the session's scale. With the pack on, a 1x session still
runs the upscaled rasterization pass. That pass has standing
write-after-write reports on the per-tile shading buffers, and an always-off
1x run never exercises it. At 1x the references therefore also include a
pack-on session of the same kind on the build before the change. A change
that adds no hazard then shows no new signatures, and nobody has to
classify the standing reports by hand.
