// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace RDP
{
namespace detail
{
// Each level halves both sides with floor, never below 1. The shaders address
// level n as dim >> n (hires_level_dim), so the dimensions must stay exactly
// this sequence whatever filter builds the content.
inline unsigned hires_mip_next_dim(unsigned dim)
{
	return std::max(dim >> 1, 1u);
}

inline unsigned hires_replacement_mip_levels(unsigned w, unsigned h)
{
	unsigned levels = 1;
	while (w > 1 || h > 1)
	{
		w = hires_mip_next_dim(w);
		h = hires_mip_next_dim(h);
		levels++;
	}
	return levels;
}

// The source texels one output texel covers along one axis, and the length of
// each overlap in units of 1 / dst_dim source texels, reduced to lowest terms.
// Output texel i spans [i * src / dst, (i + 1) * src / dst) source texels:
// - even src: texels 2i and 2i+1, equally;
// - odd src = 2m + 1 > 1 (dst = m): texels 2i, 2i+1 and 2i+2, weighted m - i,
//   m and i + 1 (sum 2m + 1), so every source texel contributes m in total and
//   the last row or column is kept;
// - src = 1: the texel itself.
struct HiresMipAxisTaps
{
	unsigned first;
	unsigned count;
	uint32_t weight[3];
};

inline HiresMipAxisTaps hires_mip_axis_taps(unsigned src_dim, unsigned i)
{
	if (src_dim <= 1)
		return { 0, 1, { 1, 0, 0 } };
	if ((src_dim & 1u) == 0)
		return { 2 * i, 2, { 1, 1, 0 } };
	const unsigned m = src_dim >> 1;
	return { 2 * i, 3, { m - i, m, i + 1 } };
}

// Sum of the axis weights of any output texel.
inline uint32_t hires_mip_axis_denominator(unsigned src_dim)
{
	if (src_dim <= 1)
		return 1;
	return (src_dim & 1u) ? src_dim : 2;
}

// Alpha-weighted area reduce of one RGBA8 level to the next. RGB is weighted by
// area times alpha and renormalized, so transparent texels add none, while alpha
// takes the area-weighted average. A block with no opacity at all takes the
// plain average of its RGB, for draws that never read texture alpha. All round
// to nearest, half up, in exact integers. Where both sides are even (or 1) the
// weights are all equal and this is the alpha-weighted 2x2 box, byte for byte.
inline void downsample_replacement_rgba8_area(const std::vector<uint8_t> &src, unsigned sw, unsigned sh,
                                              std::vector<uint8_t> &dst)
{
	const unsigned dw = hires_mip_next_dim(sw), dh = hires_mip_next_dim(sh);
	const uint64_t den = uint64_t(hires_mip_axis_denominator(sw)) * hires_mip_axis_denominator(sh);
	dst.resize(size_t(dw) * size_t(dh) * 4u);
	for (unsigned y = 0; y < dh; y++)
	{
		const HiresMipAxisTaps ty = hires_mip_axis_taps(sh, y);
		for (unsigned x = 0; x < dw; x++)
		{
			const HiresMipAxisTaps tx = hires_mip_axis_taps(sw, x);
			uint64_t rsum = 0, gsum = 0, bsum = 0, asum = 0;
			for (unsigned j = 0; j < ty.count; j++)
			{
				const uint8_t *row = &src[4u * size_t(ty.first + j) * sw];
				for (unsigned i = 0; i < tx.count; i++)
				{
					const uint8_t *t = &row[4u * size_t(tx.first + i)];
					const uint64_t wa = uint64_t(tx.weight[i]) * ty.weight[j] * t[3];
					rsum += wa * t[0];
					gsum += wa * t[1];
					bsum += wa * t[2];
					asum += wa;
				}
			}
			uint8_t *d = &dst[4u * (size_t(y) * dw + x)];
			if (asum != 0)
			{
				d[0] = uint8_t((rsum + asum / 2) / asum);
				d[1] = uint8_t((gsum + asum / 2) / asum);
				d[2] = uint8_t((bsum + asum / 2) / asum);
			}
			else
			{
				for (unsigned c = 0; c < 3; c++)
				{
					uint64_t sum = 0;
					for (unsigned j = 0; j < ty.count; j++)
						for (unsigned i = 0; i < tx.count; i++)
							sum += uint64_t(tx.weight[i]) * ty.weight[j] * src[4u * (size_t(ty.first + j) * sw + tx.first + i) + c];
					d[c] = uint8_t((sum + den / 2) / den);
				}
			}
			d[3] = uint8_t((asum + den / 2) / den);
		}
	}
}

// Fills levels[1..] from levels[0] (w x h RGBA8), one level per halving down
// to 1x1.
inline void build_replacement_mip_chain(std::vector<std::vector<uint8_t>> &levels, unsigned w, unsigned h)
{
	levels.resize(hires_replacement_mip_levels(w, h));
	for (size_t level = 1; level < levels.size(); level++)
	{
		downsample_replacement_rgba8_area(levels[level - 1], w, h, levels[level]);
		w = hires_mip_next_dim(w);
		h = hires_mip_next_dim(h);
	}
}
} // namespace detail
} // namespace RDP
