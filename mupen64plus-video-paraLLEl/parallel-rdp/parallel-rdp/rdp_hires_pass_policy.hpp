// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_data_structures.hpp"
#include "rdp_hires_rect_read.hpp"
#include "rdp_hires_runtime_policy.hpp"
#include "rdp_hires_tile_levels.hpp"
#include <bitset>
#include <cstddef>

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

// The filter mode as a specialized replacement pipeline receives it, in the
// dither/size/format specialization constant. hires_filter_select in
// shaders/hires_mip_filter.h is the decoder. The native program and the
// generic replacement pipeline never get these bits.
inline uint32_t hires_filter_specialization(unsigned filter_mode)
{
	return (filter_mode + 1u) << 24;
}

// Mirror tile_uses_hires_replacement and shade_pixel on the final tile snapshot.
// prepare_draw's lookup pair alone misses pipelined reads of tile0 and mip levels.
inline bool draw_needs_replacement(unsigned tile, StaticRasterizationFlags flags,
                                   const TileInfo (&tiles)[Limits::MaxNumTiles])
{
	auto bound = [&](unsigned index) {
		return tile_has_hires_replacement(tiles[index & 7]);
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

// Whether shade_pixel places this upscaled texture rectangle's replacement with
// hires_filtered_rectangle_offset(). A rectangle that keeps its native-resolution
// snap samples at native pixels, where the offset is 0.
inline bool places_filtered_rectangle(unsigned tile, uint32_t setup_flags, StaticRasterizationFlags flags,
                                      const TileInfo (&tiles)[Limits::MaxNumTiles])
{
	return (flags & RASTERIZATION_SAMPLE_MODE_BIT) != 0 &&
	       (flags & (RASTERIZATION_COPY_BIT | RASTERIZATION_PERSPECTIVE_CORRECT_BIT)) == 0 &&
	       (setup_flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) == 0 && draw_needs_replacement(tile, flags, tiles);
}

// Above 1x the existing presented domain stays allocated independently
// of provider lifetime. Only a real detach needs to overwrite its samples.
enum class HiresPresentationAction
{
	Keep,
	Allocate,
	Release,
	Reseed
};

inline HiresPresentationAction hires_presentation_action(unsigned scale, bool was_attached, bool attached)
{
	if (was_attached == attached)
		return HiresPresentationAction::Keep;
	if (scale > 1)
		return attached ? HiresPresentationAction::Keep : HiresPresentationAction::Reseed;
	return attached ? HiresPresentationAction::Allocate : HiresPresentationAction::Release;
}

// update_upscaled_domain_pre.comp lays samples out as contiguous RDRAM
// planes. Seed even words equal to the reference: a replacement may have
// changed the presented samples without ever changing the native word.
template <typename Command, typename Buffer, typename Barrier>
void reseed_upscaled_planes(Command &cmd, unsigned scale, const Buffer &native, std::size_t offset, std::size_t bytes,
                            const Buffer &hidden, std::size_t hidden_bytes, Buffer &reference, Buffer &color_depth,
                            Buffer &coverage, Barrier reference_ready)
{
	// Read host-imported RDRAM just once. Every sample uses the same snapshot.
	cmd.copy_buffer(reference, 0, native, offset, bytes);
	reference_ready();
	for (unsigned sample = 0; sample < scale * scale; sample++)
	{
		cmd.copy_buffer(color_depth, sample * bytes, reference, 0, bytes);
		cmd.copy_buffer(coverage, sample * hidden_bytes, hidden, 0, hidden_bytes);
	}
}

// One indirect dispatch consumes every primitive sharing a static state.
// Preserve the cache keys, flush boundaries and primitive order.
class HiresRasterBatches
{
public:
	void reset()
	{
		states.reset();
		tile_states.reset();
		tile_levels.reset();
		hits.reset();
	}

	// Lookup may settle a descriptor during this very draw. Keep its
	// ordering relative to normalization and the tile snapshot explicit.
	template <typename Replacements, typename Finalize>
	InstanceIndices prepare_and_record(Replacements &replacements, unsigned tile,
	                                   const TileInfo (&tiles)[Limits::MaxNumTiles],
	                                   const StaticRasterizationState &input, const DepthBlendState &depth,
	                                   const HiresRectRead &rect_read, bool ubershader, Finalize finalize)
	{
		const auto binding = replacements.prepare_draw(tile, input.flags, depth, rect_read);
		const auto normalized = finalize(binding);
		return record(normalized, tile, tiles, binding.instance_flags(normalized.flags),
		              replacements.attached(), ubershader);
	}

	// There is no independent cache insertion path. The same normalized
	// state and settled tile bindings drive selection and the GPU snapshot.
	InstanceIndices record(const StaticRasterizationState &normalized, unsigned tile,
	                       const TileInfo (&tiles)[Limits::MaxNumTiles], uint8_t instance_flags,
	                       bool attached, bool ubershader)
	{
		InstanceIndices indices = {};
		indices.static_index = states.add(normalized);
		indices.hires_flags = instance_flags;
		const unsigned index = indices.static_index;
		if (attached && !ubershader && !hits[index] &&
		    ((instance_flags & INSTANCE_HIRES_ALPHA_KILL_BIT) || draw_needs_replacement(tile, normalized.flags, tiles)))
			hits.set(index);
		for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
		{
			const unsigned known = tile_states.size();
			indices.tile_indices[i] = tile_states.add(tiles[i]);
			if (tile_states.size() != known)
				tile_levels.fill(indices.tile_indices[i], tiles[i]);
		}
		return indices;
	}

	using States = StateCache<StaticRasterizationState, Limits::MaxStaticRasterizationStates>;
	using TileStates = StateCache<TileInfo, Limits::MaxTileInfoStates>;
	const States &static_cache() const { return states; }
	const TileStates &tile_cache() const { return tile_states; }
	// Uploaded beside tile_cache(); indexed by the same snapshot index.
	const HiresTileLevels &tile_level_cache() const { return tile_levels; }
	bool any() const { return hits.any(); }

	struct Dispatch
	{
		bool replace;
		bool allow_generic;
	};

	Dispatch dispatch(unsigned index, bool presented_pass, bool force_sync) const
	{
		// Pin both programs for capture runs, independent of compilation progress.
		return { presented_pass && hits[index], !force_sync };
	}

private:
	States states;
	TileStates tile_states;
	HiresTileLevels tile_levels;
	std::bitset<Limits::MaxStaticRasterizationStates> hits;
};
}
}
