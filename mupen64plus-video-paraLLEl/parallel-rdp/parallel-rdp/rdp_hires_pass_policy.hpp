// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_data_structures.hpp"
#include "rdp_hires_runtime_policy.hpp"
#include <bitset>
#include <utility>

// Which rasterization passes sample hi-res replacements (ADR-0020).
//
// The native-resolution pass writes color and depth to RDRAM, where the CPU can
// read them, so it must render with the game's own textures whenever a separate
// presented pass exists. Upscaling always has one. At 1x the renderer adds a
// presented pass at native resolution while a replacement provider is attached;
// otherwise the native pass is the presented image and replacement would reach
// RDRAM.

namespace RDP
{
namespace detail
{
// Whether framebuffers keep a presented copy (the upscaled domain) that a second
// pass renders into and VI scans out.
inline bool needs_presented_pass(unsigned upscaling, bool replacement_attached)
{
	return upscaling > 1 || replacement_attached;
}

// Whether one rasterization pass samples replacements. `presented_pass` is true
// for the pass that renders into the presented copy.
inline bool pass_samples_replacements(bool presented_pass, bool has_presented_pass)
{
	return presented_pass || !has_presented_pass;
}

// Mirror tile_uses_hires_replacement and shade_pixel on the final tile snapshot.
// prepare_draw's lookup pair alone misses pipelined reads of tile0 and mip levels.
inline bool draw_needs_replacement(unsigned tile, StaticRasterizationFlags flags,
                                   const TileInfo (&tiles)[Limits::MaxNumTiles])
{
	auto bound = [&](unsigned index) {
		const auto &r = tiles[index & 7].replacement;
		return hires_descriptor_index_valid(r.repl_desc_index) &&
		       r.repl_orig_w && r.repl_orig_h && r.repl_w && r.repl_h;
	};
	if (flags & RASTERIZATION_FILL_BIT)
		return false;
	if (flags & RASTERIZATION_COPY_BIT)
		return bound(tile);

	const bool first = flags & (RASTERIZATION_USES_TEXEL0_BIT | RASTERIZATION_USES_PIPELINED_TEXEL1_BIT);
	// The conversion cycle consumes the first sample directly.
	const bool second = (flags & RASTERIZATION_USES_TEXEL1_BIT) &&
	                    (!(flags & RASTERIZATION_CONVERT_ONE_BIT) || (flags & RASTERIZATION_BILERP_1_BIT));
	if (!(flags & RASTERIZATION_TEX_LOD_ENABLE_BIT))
		return (first && bound(tile)) || (second && bound(tile + 1));

	// compute_lod_2cycle can collapse both reads onto the distant level.
	// Detail mode advances up to one level beyond max_level. The precise
	// level depends on per-pixel derivatives unavailable at binning time.
	if (!first && !second)
		return false;
	const unsigned last = ((tile >> 3) & 7) + ((flags & RASTERIZATION_DETAIL_LOD_ENABLE_BIT) ? 1u : 0u);
	for (unsigned level = 0; level <= last; level++)
		if (bound(tile + level))
			return true;
	return false;
}

// Native RDRAM cannot reconstruct the subpixel history at scales above
// 1x. The first affected pass forks the current image. Later passes must
// keep blending into both histories, including passes with no hits.
template <typename Domain>
class PackOffHistory
{
public:
	Domain domain = {};

	bool active() const { return diverged; }
	void reset() { diverged = false; }

	template <typename Copy>
	void begin_pass(bool affected, Copy copy)
	{
		if (affected && !diverged)
		{
			copy(domain);
			diverged = true;
		}
	}

	void detach(Domain &presented)
	{
		if (diverged)
			presented = std::move(domain);
		domain = {};
		reset();
	}

private:
	bool diverged = false;
};

// One indirect dispatch consumes every primitive sharing a static state.
// Preserve the cache keys, flush boundaries and primitive order.
class HiresRasterBatches
{
public:
	void reset()
	{
		states.reset();
		tile_states.reset();
		hits.reset();
	}

	struct PreparedDraw
	{
		StaticRasterizationState normalized;
		bool changed_rect;
	};

	// Lookup may settle a descriptor during this very draw. Keep its
	// ordering relative to normalization and the tile snapshot explicit.
	template <typename Replacements, typename Finalize>
	InstanceIndices prepare_and_record(Replacements &replacements, unsigned tile,
	                                   const TileInfo (&tiles)[Limits::MaxNumTiles],
	                                   const StaticRasterizationState &input, const DepthBlendState &depth,
	                                   bool ubershader, Finalize finalize)
	{
		const auto binding = replacements.prepare_draw(tile, input.flags, depth);
		const auto draw = finalize(binding);
		return record(draw.normalized, tile, tiles, binding.instance_flags(),
		              replacements.attached(), ubershader, draw.changed_rect);
	}

	// There is no independent cache insertion path. The same normalized
	// state and settled tile bindings drive selection and the GPU snapshot.
	InstanceIndices record(const StaticRasterizationState &normalized, unsigned tile,
	                       const TileInfo (&tiles)[Limits::MaxNumTiles], uint8_t instance_flags,
	                       bool attached, bool ubershader, bool changed_rect = false)
	{
		InstanceIndices indices = {};
		indices.static_index = states.add(normalized);
		indices.hires_flags = instance_flags;
		const unsigned index = indices.static_index;
		if (attached && !ubershader && !hits[index] &&
		    (changed_rect || (instance_flags & INSTANCE_HIRES_ALPHA_KILL_BIT) ||
		     draw_needs_replacement(tile, normalized.flags, tiles)))
			hits.set(index);
		for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
			indices.tile_indices[i] = tile_states.add(tiles[i]);
		return indices;
	}

	using States = StateCache<StaticRasterizationState, Limits::MaxStaticRasterizationStates>;
	using TileStates = StateCache<TileInfo, Limits::MaxTileInfoStates>;
	const States &static_cache() const { return states; }
	const TileStates &tile_cache() const { return tile_states; }
	bool any() const { return hits.any(); }

	bool use_replacement(unsigned index, bool presented_pass) const
	{
		return presented_pass && hits[index];
	}

private:
	States states;
	TileStates tile_states;
	std::bitset<Limits::MaxStaticRasterizationStates> hits;
};
}
}
