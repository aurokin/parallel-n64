// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_data_structures.hpp"
#include "rdp_hires_runtime_policy.hpp"
#include <cassert>
#include <cstdint>

namespace RDP
{
namespace detail
{
// The rasterizer's replacement addressing helpers, compiled as C++ so the CPU
// runs the same definitions. The header's functions are plain (non-inline)
// definitions; internal linkage lets every translation unit include them.
namespace hires_shader
{
namespace
{
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "shaders/hires_addressing.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
}
}

// The shader's tile_uses_hires_replacement without the per-pass switch.
inline bool tile_has_hires_replacement(const TileInfo &tile)
{
	const auto &r = tile.replacement;
	return hires_descriptor_index_valid(r.repl_desc_index) &&
	       r.repl_orig_w && r.repl_orig_h && r.repl_w && r.repl_h;
}

// One row of the rasterizer's hires_tile_levels buffer: period S, clamp tap S,
// period T, clamp tap T. The word layout is in shaders/hires_addressing.h.
struct HiresTileLevel
{
	uint32_t words[4];
};
static_assert(sizeof(HiresTileLevel) == 16, "HiresTileLevel must be one uvec4.");

// Encode one axis of one level. Inverse of hires_level_period and
// hires_level_last for the parts the shader reads: the period when the axis
// wraps, the clamp tap when its clamp bit is set.
inline void encode_hires_level_axis(uint32_t &period_word, uint32_t &last_word, int period,
                                    int last_base, int last_phase, bool clamp_bit)
{
	using namespace hires_shader;
	if (!clamp_bit)
	{
		period_word = uint32_t(period);
		last_word = 0;
		return;
	}
	const int64_t biased = int64_t(last_base) + 1 + HIRES_LAST_BIAS;
	assert(biased >= 0 && biased < (int64_t(1) << (HIRES_LAST_LOW_BITS + 4)));
	assert(period >= 0 && period < (1 << HIRES_CLAMPED_PERIOD_BITS));
	assert(last_phase >= 0 && last_phase < 256);
	const uint32_t bits = uint32_t(biased);
	period_word = uint32_t(period) | ((bits >> HIRES_LAST_LOW_BITS) << HIRES_CLAMPED_PERIOD_BITS);
	last_word = ((bits & ((1u << HIRES_LAST_LOW_BITS) - 1u)) << 8) | uint32_t(last_phase);
}

// Per tile snapshot and mip level, the clamp tap and wrap period the
// rasterizer would otherwise recompute for every pixel (ADR-0033). Rows are
// written only for snapshots that carry a replacement, when the snapshot
// first enters the tile cache, and only up to the image's last mip level.
// The shader reads no other row: it reads a snapshot's rows only when
// tile_uses_hires_replacement holds for that snapshot, and never above
// findMSB(max(repl_w, repl_h)).
class HiresTileLevels
{
public:
	static constexpr unsigned MaxLevels = unsigned(hires_shader::HIRES_TILE_LEVELS);

	void reset()
	{
		used_states = 0;
	}

	void fill(unsigned tile_index, const TileInfo &tile)
	{
		using namespace hires_shader;
		assert(tile_index < Limits::MaxTileInfoStates);
		if (!tile_has_hires_replacement(tile))
			return;
		const auto &r = tile.replacement;
		const Axis s = axis(int(tile.size.slo), int(tile.size.shi), tile.meta.mask_s,
		                    (tile.meta.flags & TILE_INFO_CLAMP_S_BIT) != 0,
		                    (tile.meta.flags & TILE_INFO_MIRROR_S_BIT) != 0, r.repl_w, r.repl_orig_w);
		const Axis t = axis(int(tile.size.tlo), int(tile.size.thi), tile.meta.mask_t,
		                    (tile.meta.flags & TILE_INFO_CLAMP_T_BIT) != 0,
		                    (tile.meta.flags & TILE_INFO_MIRROR_T_BIT) != 0, r.repl_h, r.repl_orig_h);
		const int top = top_level(r.repl_w > r.repl_h ? r.repl_w : r.repl_h);
		for (int level = 0; level <= top; level++)
		{
			auto &row = rows[hires_tile_level_slot(int(tile_index), level)];
			s.encode(level, row.words[0], row.words[1]);
			t.encode(level, row.words[2], row.words[3]);
		}
		if (tile_index >= used_states)
			used_states = tile_index + 1;
	}

	bool empty() const
	{
		return used_states == 0;
	}

	unsigned byte_size() const
	{
		return used_states * MaxLevels * unsigned(sizeof(HiresTileLevel));
	}

	const HiresTileLevel *data() const
	{
		return rows;
	}

	static constexpr unsigned capacity_bytes()
	{
		return Limits::MaxTileInfoStates * MaxLevels * unsigned(sizeof(HiresTileLevel));
	}

private:
	struct Axis
	{
		int extent;
		int mode;
		bool clamp_bit;
		int mask;
		int dim;
		int orig;

		void encode(int level, uint32_t &period_word, uint32_t &last_word) const
		{
			using namespace hires_shader;
			const int level_dim = hires_level_dim(dim, level);
			const int period = mode != HIRES_ADDRESS_CLAMP ? hires_address_period(mask, level_dim, orig) : 0;
			HiresTap last = {};
			if (clamp_bit)
				last = hires_clamp_last_tap(extent, level_dim, orig);
			encode_hires_level_axis(period_word, last_word, period, last.base, last.phase, clamp_bit);
		}
	};

	// orig_dim as the shader sees it: max(repl_orig, 1). A replaced tile has
	// nonzero dimensions, so this is the stored value.
	static Axis axis(int lo, int hi, int mask, bool clamp_bit, bool mirror_bit, int dim, int orig)
	{
		using namespace hires_shader;
		const int extent = hires_address_extent(lo, hi);
		return { extent, hires_address_mode(mask, clamp_bit, mirror_bit, extent), clamp_bit, mask, dim, orig };
	}

	// findMSB of the larger dimension: the highest level the shader samples.
	static int top_level(unsigned dim)
	{
		int level = -1;
		for (; dim; dim >>= 1)
			level++;
		return level;
	}

	unsigned used_states = 0;
	HiresTileLevel rows[Limits::MaxTileInfoStates * MaxLevels];
};
}
}
