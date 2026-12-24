// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

// One output row where both sides are even, from the source row at src and the
// one after it. Same result as the general reduce below, byte for byte: with
// four equal alphas the weights cancel to (sum + 2) / 4 per channel, whether the
// alpha is zero or not, and most blocks of most packs are like that.
inline void downsample_replacement_even_row(const uint8_t *src, unsigned sw, unsigned dw, uint8_t *dst)
{
	const uint8_t *below = src + 4u * size_t(sw);
	for (unsigned x = 0; x < dw; x++, src += 8, below += 8, dst += 4)
	{
		if (src[3] == src[7] && src[3] == below[3] && src[3] == below[7])
		{
			// Two channels per word, 16 bits each: four bytes and the rounding fit.
			uint32_t t[4];
			memcpy(&t[0], src, 8);
			memcpy(&t[2], below, 8);
			uint32_t low = 0x00020002u, high = 0x00020002u;
			for (uint32_t texel : t)
			{
				low += texel & 0x00ff00ffu;
				high += (texel >> 8) & 0x00ff00ffu;
			}
			const uint32_t reduced = ((low >> 2) & 0x00ff00ffu) | (((high >> 2) & 0x00ff00ffu) << 8);
			memcpy(dst, &reduced, 4);
			continue;
		}
		const uint32_t a[4] = { src[3], src[7], below[3], below[7] };
		const uint32_t asum = a[0] + a[1] + a[2] + a[3];
		for (unsigned c = 0; c < 3; c++)
			dst[c] = uint8_t((a[0] * src[c] + a[1] * src[4 + c] + a[2] * below[c] + a[3] * below[4 + c] + asum / 2) / asum);
		dst[3] = uint8_t((asum + 2) / 4);
	}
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
	const bool even = !(sw & 1u) && !(sh & 1u);
	for (unsigned y = 0; y < dh; y++)
	{
		if (even)
		{
			downsample_replacement_even_row(&src[8u * size_t(y) * sw], sw, dw, &dst[4u * size_t(y) * dw]);
			continue;
		}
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
