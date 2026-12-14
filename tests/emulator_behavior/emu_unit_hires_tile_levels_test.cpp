// The rasterizer reads each replaced tile snapshot's clamp tap and wrap period
// from a table the CPU fills when the snapshot enters the tile cache
// (ADR-0033). This test fills it through the renderer's own recording path,
// reads every row back the way texture.h does, and compares the result with
// the per-pixel computation the shader ran before the table existed.

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <vector>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_pass_policy.hpp"

using namespace RDP;
using namespace RDP::detail;
using namespace RDP::detail::hires_shader;

namespace
{
unsigned failures = 0;

void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

// One axis of a tile, as SetTile and SetTileSize leave it.
struct AxisCase
{
	uint32_t lo, hi; // 10.2 bounds
	uint8_t mask;
	bool clamp, mirror;
	uint16_t repl, orig;
};

TileInfo make_tile(const AxisCase &s, const AxisCase &t, uint32_t desc)
{
	TileInfo tile = {};
	tile.size.slo = s.lo;
	tile.size.shi = s.hi;
	tile.size.tlo = t.lo;
	tile.size.thi = t.hi;
	tile.meta.mask_s = s.mask;
	tile.meta.mask_t = t.mask;
	tile.meta.flags = (s.clamp ? TILE_INFO_CLAMP_S_BIT : 0) | (s.mirror ? TILE_INFO_MIRROR_S_BIT : 0) |
	                  (t.clamp ? TILE_INFO_CLAMP_T_BIT : 0) | (t.mirror ? TILE_INFO_MIRROR_T_BIT : 0);
	tile.replacement.repl_w = s.repl;
	tile.replacement.repl_h = t.repl;
	tile.replacement.repl_orig_w = s.orig;
	tile.replacement.repl_orig_h = t.orig;
	tile.replacement.repl_desc_index = desc;
	return tile;
}

// texture.h before ADR-0033 computed both values per pixel from the tile:
// level_dims = max(ivec2(repl_w, repl_h) >> level, ivec2(1)) and
// orig_dims = max(ivec2(repl_orig_w, repl_orig_h), ivec2(1)).
int reference_level_dim(int dim, int level)
{
	return std::max(dim >> level, 1);
}

HiresTap reference_last(int lo, int hi, int dim, int orig, int level)
{
	HiresTap last = hires_scaled_tap(hires_address_extent(lo, hi) * 32, reference_level_dim(dim, level),
	                                 std::max(orig, 1), false);
	last.base--;
	return last;
}

int reference_period(int mask, int dim, int orig, int level)
{
	return hires_address_period(mask, reference_level_dim(dim, level), std::max(orig, 1));
}

// The highest level sample_hires_replacement_texel_fp5 can reach:
// findMSB(max(repl_dims)) after the LOD clamp; level + 1 only below it.
int reference_top_level(int w, int h)
{
	int top = -1;
	for (unsigned v = unsigned(std::max(w, h)); v; v >>= 1)
		top++;
	return top;
}

struct AxisView
{
	int lo, hi, mask;
	bool clamp, mirror;
	int dim, orig;
};

// Compare one axis of one row with the reference, as the shader decodes it.
void check_axis(const AxisView &a, int level, int period_word, int last_word, unsigned index)
{
	const int extent = hires_address_extent(a.lo, a.hi);
	const int mode = hires_address_mode(a.mask, a.clamp, a.mirror, extent);
	const int level_dim = hires_level_dim(a.dim, level);
	if (level_dim != reference_level_dim(a.dim, level))
	{
		std::cerr << "FAIL: level dimension, dim " << a.dim << " level " << level << '\n';
		failures++;
	}

	// The shader reads the period only when the axis wraps.
	if (mode != HIRES_ADDRESS_CLAMP)
	{
		const int period = hires_level_period(period_word, a.clamp);
		const int expected = reference_period(a.mask, a.dim, a.orig, level);
		if (period != expected)
		{
			std::cerr << "FAIL: period, snapshot " << index << " level " << level << " mask " << a.mask
			          << " dim " << a.dim << " orig " << a.orig << " clamp " << a.clamp << ": expected " << expected
			          << " got " << period << '\n';
			failures++;
		}
	}

	// The shader reads the clamp tap only when the clamp bit is set.
	if (a.clamp)
	{
		const HiresTap last = hires_level_last(period_word, last_word);
		const HiresTap expected = reference_last(a.lo, a.hi, a.dim, a.orig, level);
		if (last.base != expected.base || last.phase != expected.phase)
		{
			std::cerr << "FAIL: clamp tap, snapshot " << index << " level " << level << " extent " << extent
			          << " dim " << a.dim << " orig " << a.orig << ": expected " << expected.base << '/'
			          << expected.phase << " got " << last.base << '/' << last.phase << '\n';
			failures++;
		}
		// And the clamped taps it produces equal the old composite.
		for (int coord : { -65535, -1, 0, 31, 32 * extent - 1, 32 * extent, 32 * extent + 17, 1048575 })
			for (bool linear : { false, true })
			{
				const HiresTap now = hires_tap_position_clamped(coord, linear, linear, level_dim, std::max(a.orig, 1),
				                                                true, last);
				const HiresTap before = hires_tap_position(coord, linear, linear, reference_level_dim(a.dim, level),
				                                           std::max(a.orig, 1), true, extent);
				if (now.base != before.base || now.phase != before.phase)
				{
					std::cerr << "FAIL: clamped tap at " << coord << ", snapshot " << index << " level " << level
					          << '\n';
					failures++;
				}
			}
	}
}

void check_cache(const HiresRasterBatches &batches, std::vector<bool> &seen_rows)
{
	const auto &tiles = batches.tile_cache();
	const auto &levels = batches.tile_level_cache();
	unsigned last_replaced = 0;
	for (unsigned index = 0; index < tiles.size(); index++)
	{
		const TileInfo &tile = tiles.data()[index];
		if (!tile_has_hires_replacement(tile))
		{
			// Never written: the rows of an unreplaced snapshot keep what they held.
			for (unsigned level = 0; level < HiresTileLevels::MaxLevels; level++)
				if (!seen_rows[index * HiresTileLevels::MaxLevels + level])
					for (uint32_t w : levels.data()[hires_tile_level_slot(int(index), int(level))].words)
						check(w == 0, "a row of an unreplaced snapshot was written");
			continue;
		}
		last_replaced = index + 1;
		const auto &r = tile.replacement;
		const int top = reference_top_level(r.repl_w, r.repl_h);
		check(top < int(HiresTileLevels::MaxLevels), "a 16-bit dimension has at most 16 levels");
		const AxisView s = { int(tile.size.slo), int(tile.size.shi), tile.meta.mask_s,
		                     (tile.meta.flags & TILE_INFO_CLAMP_S_BIT) != 0,
		                     (tile.meta.flags & TILE_INFO_MIRROR_S_BIT) != 0, r.repl_w, r.repl_orig_w };
		const AxisView t = { int(tile.size.tlo), int(tile.size.thi), tile.meta.mask_t,
		                     (tile.meta.flags & TILE_INFO_CLAMP_T_BIT) != 0,
		                     (tile.meta.flags & TILE_INFO_MIRROR_T_BIT) != 0, r.repl_h, r.repl_orig_h };
		for (int level = 0; level <= top; level++)
		{
			// texture.h: ivec4(hires_tile_levels.elems[hires_tile_level_slot(tile_index, level)])
			const int slot = hires_tile_level_slot(int(index), level);
			seen_rows[slot] = true;
			const uint32_t *w = levels.data()[slot].words;
			check(int32_t(w[0]) >= 0 && int32_t(w[1]) >= 0 && int32_t(w[2]) >= 0 && int32_t(w[3]) >= 0,
			      "every word is below 2^31");
			check_axis(s, level, int(w[0]), int(w[1]), index);
			check_axis(t, level, int(w[2]), int(w[3]), index);
		}
	}
	check(levels.byte_size() == last_replaced * HiresTileLevels::MaxLevels * sizeof(HiresTileLevel),
	      "the upload covers every replaced snapshot and nothing beyond the last one");
}
}

int main()
{
	// Extents from 12-bit bounds: one texel, a 32-texel strip, the widest
	// tile, a reversed (negative) tile, and one ending on a fraction.
	const std::pair<uint32_t, uint32_t> bounds[] = {
		{ 0, 0 }, { 8, 31 * 4 + 8 }, { 0, 4095 }, { 400, 100 }, { 3, 4094 },
	};
	const uint16_t repls[] = { 1, 2, 3, 64, 1000, 4096, 65535 };
	const uint16_t origs[] = { 1, 2, 3, 32, 320, 65535 };
	const uint8_t masks[] = { 0, 1, 5, 9, 10, 15 };

	std::vector<AxisCase> axes;
	for (auto b : bounds)
		for (uint16_t repl : repls)
			for (uint16_t orig : origs)
				for (uint8_t mask : masks)
					for (int bits = 0; bits < 4; bits++)
						axes.push_back({ b.first, b.second, mask, (bits & 1) != 0, (bits & 2) != 0, repl, orig });

	// The tile cache and the level table are each a few hundred KB.
	auto batches = std::make_unique<HiresRasterBatches>();
	std::vector<bool> seen_rows(Limits::MaxTileInfoStates * HiresTileLevels::MaxLevels, false);
	const StaticRasterizationState state = {};
	TileInfo tiles[Limits::MaxNumTiles] = {};
	unsigned filled = 0, records = 0, flushes = 0;
	size_t next = 0;
	auto flush = [&]() {
		check_cache(*batches, seen_rows);
		batches->reset();
		flushes++;
	};
	while (next < axes.size())
	{
		for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
		{
			const AxisCase &s = axes[next % axes.size()];
			// T walks the list from the far end so the two axes differ.
			const AxisCase &t = axes[(axes.size() - 1 - next * 7 % axes.size())];
			// Slots 6 and 7 carry no replacement and an earlier tile again,
			// which the cache dedups to the same snapshot and row.
			if (i == 6)
				tiles[i] = make_tile(s, t, 0xffffffffu);
			else if (i == 7)
				tiles[i] = tiles[0];
			else
			{
				tiles[i] = make_tile(s, t, uint32_t(next % 4096));
				next++;
				filled++;
			}
		}
		batches->record(state, 0, tiles, 0, true, false);
		records++;
		if (batches->tile_cache().size() + Limits::MaxNumTiles > Limits::MaxTileInfoStates)
			flush();
	}
	flush();

	// The worst cases the packing must hold exactly.
	{
		check(reference_period(15, 65535, 1, 0) == 2147450880, "unclamped period up to mask 15");
		const AxisCase wide = { 0, 4095, 15, false, false, 65535, 1 };
		const AxisCase clamped_wrap = { 0, 4095, 9, true, true, 65535, 1 };
		const AxisCase negative = { 4092, 0, 3, true, false, 65535, 1 };
		const AxisCase clamped_far = { 0, 4095, 0, true, false, 65535, 1 };
		batches->reset();
		std::fill(seen_rows.begin(), seen_rows.end(), false);
		TileInfo edge[Limits::MaxNumTiles] = {
			make_tile(wide, clamped_wrap, 1), make_tile(negative, clamped_far, 2),
			make_tile(clamped_wrap, negative, 3), make_tile(clamped_far, wide, 4),
			make_tile(wide, wide, 5), make_tile(negative, negative, 6),
			make_tile(clamped_wrap, clamped_wrap, 7), make_tile(clamped_far, clamped_far, 8),
		};
		batches->record(state, 0, edge, 0, true, false);
		check_cache(*batches, seen_rows);
	}

	if (failures)
	{
		std::cerr << failures << " mismatches\n";
		return 1;
	}
	std::cout << "hires tile levels: " << filled << " replaced tiles in " << records << " draws, " << flushes
	          << " flushes, every reachable level matches\n";
	return 0;
}
