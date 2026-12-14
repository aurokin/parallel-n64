# ADR-0033: Precompute the replacement clamp tap and wrap period per tile and level

- Status: Proposed, pending runtime qualification
- Date: 2026-12-14

## Context

Replacement addressing ([ADR-0010](0010-replacement-sampling-semantics.md))
maps native coordinates into each mip level of the replacement image with
exact integer division. Two of its values depend only on the tile snapshot
and the level: the final tap of a clamped axis
(`hires_clamp_last_tap`, three divisions) and the wrap period of a masked
axis (`hires_address_period`, one division). The rasterizer computed both
again for every pixel, axis and level. That is a fixed per-pixel cost in
every specialized replacement pipeline and in the generic one.

## Decision

The CPU computes both values when a tile snapshot first enters the tile
cache, with the same functions: `shaders/hires_addressing.h` compiles as
GLSL and as C++. The rasterizer reads them instead of dividing.

- A side table, not `TileInfo`, holds them: one 16-byte row per tile
  snapshot and mip level, 16 levels (a 16-bit dimension has no more), so
  64 KiB for 256 snapshots. Rows are written only for snapshots that carry
  a replacement, up to the image's last level. The shader reads a
  snapshot's rows only when it samples that snapshot's replacement, at
  levels it can reach.
- It is uploaded beside the tile snapshots through the same staged buffer
  path and barrier, and bound at set 0, binding 13. Only the replacement
  program declares that binding. `TileInfo`'s layout and binding 8 are
  shared with the native program, which stays byte-identical.
- The rows hold the exact integers, in a lossless 32-bit packing; the
  layout and its range argument are in `hires_addressing.h`. 16-bit fields
  would not be exact: a mask-15 period reaches 2^31 - 1 and a clamp tap
  1024 × 65535.
- Each axis reads its two words after the tap arithmetic, in a block of its
  own. One 16-byte read, or a read before the divisions, keeps more
  registers live, and ACO then lowers its occupancy target for some states.

## Consequences

Every sampled texel is unchanged. The shader uses the integers the same
function produced on the CPU, where it computed them before; there is no
float and no new rounding. A unit sweep fills the table through the
recording path and checks each reachable row against the per-pixel
computation, including level indexing, the `max(dim >> level, 1)` rule,
clamp-bit gating and the packing at its range limits.

Static compiler statistics over the 14 recorded 4x states, trilinear, mean
instructions added over the native program, by sampled tile count:

| | RADV (one / two tiles) | ANV (one / two tiles) | ANV textured states at SIMD32 |
|---|---|---|---|
| Filter folded (before) | +1979 / +3728 | +2320 / +4245 | 4 of 13 |
| This decision | +1705 / +3181 | +2026 / +3653 | 6 of 13 |

No state loses waves on RADV or dispatch width on ANV. The generic
replacement pipeline also shrinks on both drivers.

The CPU fills at most 16 rows per new replaced snapshot. The table costs a
host and a device buffer of 64 KiB per buffer instance and one descriptor.

Qualification requires the pack-on lanes with no moved pixel against the
previous build, the pack-math identity lab, fallback (generic-only) identity
and paired frame times at 1x and 4x.
