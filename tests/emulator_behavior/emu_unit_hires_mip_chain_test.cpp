// SPDX-License-Identifier: MIT
//
// The replacement mip chain (rdp_hires_mip_chain.hpp): an alpha-weighted area
// reduce that keeps every source texel on odd sizes.
// - NPOT sizes: every level equals a reference area filter built from the
//   overlap of source and output texel intervals, independent of the
//   reducer's closed-form taps, and lies within half a step of the exact
//   real-valued area average.
// - POT sizes, and any level whose parent has even (or unit) sides: byte for
//   byte the alpha-weighted 2x2 box the chain used before.
// - A constant image stays constant at every level; level dimensions are the
//   floor halvings the shaders address.
// - The last row and column of an odd level reach the next level.
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_mip_chain.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <numeric>
#include <random>
#include <string>
#include <vector>

using namespace RDP::detail;

namespace
{
unsigned failures;

void check(bool condition, const std::string &message)
{
	if (!condition && failures++ < 20)
		fprintf(stderr, "FAIL: %s\n", message.c_str());
}

std::string dims(unsigned w, unsigned h)
{
	return std::to_string(w) + "x" + std::to_string(h);
}

// The reduce the chain used before (A2's rdp_hires.cpp), kept here verbatim
// as the POT reference: 2x2 taps clamped to the edge, which drop the last row
// or column of an odd size.
void old_box_reduce(const std::vector<uint8_t> &src, unsigned sw, unsigned sh, std::vector<uint8_t> &dst,
                    unsigned dw, unsigned dh)
{
	dst.resize(size_t(dw) * size_t(dh) * 4u);
	for (unsigned y = 0; y < dh; y++)
	{
		unsigned sy0 = std::min(2u * y, sh - 1u);
		unsigned sy1 = std::min(2u * y + 1u, sh - 1u);
		for (unsigned x = 0; x < dw; x++)
		{
			unsigned sx0 = std::min(2u * x, sw - 1u);
			unsigned sx1 = std::min(2u * x + 1u, sw - 1u);
			const uint8_t *taps[4] = {
				&src[4u * (size_t(sy0) * sw + sx0)],
				&src[4u * (size_t(sy0) * sw + sx1)],
				&src[4u * (size_t(sy1) * sw + sx0)],
				&src[4u * (size_t(sy1) * sw + sx1)],
			};
			uint32_t rsum = 0, gsum = 0, bsum = 0, asum = 0;
			for (auto *t : taps)
			{
				uint32_t a = t[3];
				rsum += t[0] * a;
				gsum += t[1] * a;
				bsum += t[2] * a;
				asum += a;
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
				for (int c = 0; c < 3; c++)
					d[c] = uint8_t((taps[0][c] + taps[1][c] + taps[2][c] + taps[3][c] + 2) / 4);
			}
			d[3] = uint8_t((asum + 2) / 4);
		}
	}
}

// Reference axis weights: output texel i of dst spans [i * src, (i + 1) * src)
// and source texel j spans [j * dst, (j + 1) * dst), both in units of
// 1 / dst source texels. The weight of j is the overlap, divided by the gcd
// of the row so that it is in lowest terms. Only the texels the interval can
// touch are listed, from first.
struct RefAxis
{
	unsigned first;
	std::vector<uint64_t> weight;
};

std::vector<RefAxis> reference_axis(unsigned src, unsigned dst)
{
	std::vector<RefAxis> rows(dst);
	for (unsigned i = 0; i < dst; i++)
	{
		const uint64_t a = uint64_t(i) * src, b = uint64_t(i + 1) * src;
		rows[i].first = unsigned(a / dst);
		const unsigned last = unsigned(std::min<uint64_t>((b + dst - 1) / dst, src));
		uint64_t g = 0;
		for (unsigned j = rows[i].first; j < last; j++)
		{
			const uint64_t lo = std::max<uint64_t>(a, uint64_t(j) * dst);
			const uint64_t hi = std::min<uint64_t>(b, uint64_t(j + 1) * dst);
			rows[i].weight.push_back(hi > lo ? hi - lo : 0);
			g = std::gcd(g, rows[i].weight.back());
		}
		for (auto &w : rows[i].weight)
			w /= g;
	}
	return rows;
}

// One level by the reference: exact integer area weights, the same
// alpha-weighted normalization and round-half-up as the chain. Also checks
// each output against the real-valued area average (within half a step).
std::vector<uint8_t> reference_reduce(const std::vector<uint8_t> &src, unsigned sw, unsigned sh)
{
	const unsigned dw = std::max(sw / 2, 1u), dh = std::max(sh / 2, 1u);
	const auto wx = reference_axis(sw, dw), wy = reference_axis(sh, dh);
	std::vector<uint8_t> dst(size_t(dw) * dh * 4);
	for (unsigned y = 0; y < dh; y++)
		for (unsigned x = 0; x < dw; x++)
		{
			uint64_t sum[3] = {}, plain[3] = {}, asum = 0, den = 0;
			for (size_t jy = 0; jy < wy[y].weight.size(); jy++)
				for (size_t jx = 0; jx < wx[x].weight.size(); jx++)
				{
					const uint64_t w = wx[x].weight[jx] * wy[y].weight[jy];
					if (!w)
						continue;
					const unsigned sx = wx[x].first + unsigned(jx), sy = wy[y].first + unsigned(jy);
					const uint8_t *t = &src[4 * (size_t(sy) * sw + sx)];
					den += w;
					asum += w * t[3];
					for (int c = 0; c < 3; c++)
					{
						sum[c] += w * t[3] * t[c];
						plain[c] += w * t[c];
					}
				}
			uint8_t *d = &dst[4 * (size_t(y) * dw + x)];
			for (int c = 0; c < 3; c++)
			{
				d[c] = asum ? uint8_t((sum[c] + asum / 2) / asum) : uint8_t((plain[c] + den / 2) / den);
				if (asum)
					check(std::fabs(double(d[c]) - double(sum[c]) / double(asum)) <= 0.5,
					      dims(sw, sh) + ": colour more than half a step from the area average");
			}
			d[3] = uint8_t((asum + den / 2) / den);
			check(std::fabs(double(d[3]) - double(asum) / double(den)) <= 0.5,
			      dims(sw, sh) + ": alpha more than half a step from the area average");
		}
	return dst;
}

// Random RGBA with every fourth texel transparent and the rest at varied alpha.
std::vector<uint8_t> random_image(std::mt19937 &rng, unsigned w, unsigned h)
{
	std::vector<uint8_t> rgba(size_t(w) * h * 4);
	for (size_t i = 0; i < size_t(w) * h; i++)
	{
		uint8_t *p = &rgba[4 * i];
		const unsigned kind = rng() & 3;
		p[3] = kind == 0 ? 0 : kind == 1 ? 255 : uint8_t(1 + rng() % 255);
		// Half the 2x2 blocks have one alpha, as most of a real texture has.
		const size_t block = (i / w / 2) * w + (i % w) / 2;
		if (block % 2)
			p[3] = uint8_t(block * 37);
		for (int c = 0; c < 3; c++)
			p[c] = uint8_t(rng());
	}
	return rgba;
}

std::vector<std::vector<uint8_t>> chain(const std::vector<uint8_t> &level0, unsigned w, unsigned h)
{
	std::vector<std::vector<uint8_t>> levels(1, level0);
	build_replacement_mip_chain(levels, w, h);
	return levels;
}

// Every level of an NPOT chain equals the reference applied to the level above.
void check_against_reference(std::mt19937 &rng, unsigned w, unsigned h)
{
	const auto levels = chain(random_image(rng, w, h), w, h);
	unsigned lw = w, lh = h;
	for (size_t level = 1; level < levels.size(); level++)
	{
		check(levels[level] == reference_reduce(levels[level - 1], lw, lh),
		      dims(w, h) + " level " + std::to_string(level) + ": differs from the reference area filter");
		lw = std::max(lw / 2, 1u);
		lh = std::max(lh / 2, 1u);
	}
}

// Every level whose parent has even or unit sides equals the old 2x2 box of
// that parent; for POT sizes that is the whole chain.
void check_box_identity(std::mt19937 &rng, unsigned w, unsigned h, bool whole_chain)
{
	const auto levels = chain(random_image(rng, w, h), w, h);
	std::vector<uint8_t> old_level = levels[0];
	unsigned lw = w, lh = h;
	for (size_t level = 1; level < levels.size(); level++)
	{
		const unsigned nw = std::max(lw >> 1, 1u), nh = std::max(lh >> 1, 1u);
		const bool box = (lw == 1 || lw % 2 == 0) && (lh == 1 || lh % 2 == 0);
		std::vector<uint8_t> from_parent;
		old_box_reduce(levels[level - 1], lw, lh, from_parent, nw, nh);
		if (box)
			check(levels[level] == from_parent,
			      dims(w, h) + " level " + std::to_string(level) + ": even parent, but not the 2x2 box");
		std::vector<uint8_t> next;
		old_box_reduce(old_level, lw, lh, next, nw, nh);
		old_level = next;
		if (whole_chain)
			check(levels[level] == old_level,
			      dims(w, h) + " level " + std::to_string(level) + ": POT chain differs from the old chain");
		lw = nw;
		lh = nh;
	}
}

void check_dimensions_and_constant(unsigned w, unsigned h)
{
	std::vector<uint8_t> level0(size_t(w) * h * 4);
	for (size_t i = 0; i < size_t(w) * h; i++)
	{
		level0[4 * i + 0] = 201;
		level0[4 * i + 1] = 17;
		level0[4 * i + 2] = 99;
		level0[4 * i + 3] = 133;
	}
	const auto levels = chain(level0, w, h);
	unsigned lw = w, lh = h, count = 1;
	while (lw > 1 || lh > 1)
	{
		lw = std::max(lw >> 1, 1u);
		lh = std::max(lh >> 1, 1u);
		count++;
	}
	check(levels.size() == count, dims(w, h) + ": level count is not the floor-halving chain");
	lw = w;
	lh = h;
	for (size_t level = 0; level < levels.size(); level++)
	{
		check(levels[level].size() == size_t(lw) * lh * 4,
		      dims(w, h) + " level " + std::to_string(level) + ": not (w >> n) x (h >> n)");
		for (size_t i = 0; i + 3 < levels[level].size(); i += 4)
			if (levels[level][i] != 201 || levels[level][i + 1] != 17 || levels[level][i + 2] != 99 ||
			    levels[level][i + 3] != 133)
			{
				check(false, dims(w, h) + " level " + std::to_string(level) + ": a constant image changed");
				break;
			}
		lw = std::max(lw >> 1, 1u);
		lh = std::max(lh >> 1, 1u);
	}
}

// A 5-wide opaque row, black but for a white last column: the old box drops
// that column (level 1 is black); the area reduce gives the second output
// texel 2/5 of it.
void check_last_column_kept()
{
	std::vector<uint8_t> row(5 * 4, 0);
	for (unsigned x = 0; x < 5; x++)
		row[4 * x + 3] = 255;
	for (int c = 0; c < 3; c++)
		row[4 * 4 + c] = 255;
	const auto levels = chain(row, 5, 1);
	check(levels.size() == 3, "5x1: three levels");
	check(levels[1].size() == 8, "5x1: level 1 is 2x1");
	const uint8_t want[8] = { 0, 0, 0, 255, 102, 102, 102, 255 };
	check(std::equal(want, want + 8, levels[1].begin()), "5x1: level 1 does not keep the last column");
	// Level 2 from 2x1 is the box of those two: (0 + 102 + 1) / 2 = 51.
	check(levels[2].size() == 4 && levels[2][0] == 51 && levels[2][3] == 255, "5x1: level 2");
	std::vector<uint8_t> old_level1;
	old_box_reduce(row, 5, 1, old_level1, 2, 1);
	check(old_level1[4] == 0, "5x1: the old box should have dropped the last column");

	// The same along T, and the 3x3 centre-weighted case: all weights 1/3.
	std::vector<uint8_t> col(5 * 4, 0);
	for (unsigned y = 0; y < 5; y++)
		col[4 * y + 3] = 255;
	col[4 * 4 + 1] = 255;
	const auto clevels = chain(col, 1, 5);
	check(clevels[1][4 + 1] == 102 && clevels[1][1] == 0, "1x5: level 1 does not keep the last row");

	std::vector<uint8_t> nine(9 * 4, 0);
	for (unsigned i = 0; i < 9; i++)
	{
		nine[4 * i + 0] = uint8_t(i * 30);
		nine[4 * i + 3] = 255;
	}
	const auto n = chain(nine, 3, 3);
	check(n.size() == 2 && n[1].size() == 4 && n[1][0] == 120 && n[1][3] == 255, "3x3: level 1 is the plain mean");
}

// Weighted alpha: a transparent texel gives no colour beside an opaque one, and
// alpha averages by area. With no opacity at all, the stored colours average.
void check_alpha_weighting()
{
	// 3x1: transparent, opaque red, half-alpha blue. Weights 1/3 each.
	const std::vector<uint8_t> row = { 0, 90, 0, 0, 255, 0, 0, 255, 0, 0, 255, 128 };
	const auto levels = chain(row, 3, 1);
	// alpha = (0 + 255 + 128) / 3 = 127.67 -> 128; red = 255 * 255 / 383 = 169.8 -> 170;
	// blue = 255 * 128 / 383 = 85.2 -> 85.
	const uint8_t want[4] = { 170, 0, 85, 128 };
	check(levels[1].size() == 4 && std::equal(want, want + 4, levels[1].begin()), "3x1: alpha-weighted area reduce");
	const std::vector<uint8_t> clear(3 * 4, 0);
	const auto cl = chain(clear, 3, 1);
	check(cl[1] == std::vector<uint8_t>(4, 0), "3x1: transparent black stays transparent black");
	const auto kept = chain({ 30, 0, 9, 0, 60, 0, 9, 0, 90, 3, 9, 0 }, 3, 1);
	check(kept[1] == std::vector<uint8_t>{ 60, 1, 9, 0 }, "3x1: a fully transparent block keeps its stored colour");
}
}

int main()
{
	std::mt19937 rng(0x6e706f74u);

	// NPOT against the reference: odd, even-NPOT, mixed, unit sides, and sizes
	// whose odd step appears only after a few even halvings.
	const unsigned npot[][2] = {
		{ 3, 3 }, { 5, 7 }, { 7, 5 }, { 3, 1 }, { 1, 9 }, { 33, 1 }, { 9, 16 }, { 16, 9 },
		{ 45, 45 }, { 46, 64 }, { 64, 33 }, { 96, 40 }, { 100, 75 }, { 129, 127 }, { 255, 3 },
		{ 320, 240 }, { 1, 1 }, { 2, 3 }, { 6, 10 }, { 47, 1 },
	};
	for (const auto &d : npot)
		check_against_reference(rng, d[0], d[1]);

	// POT and even-parent identity with the old 2x2 box.
	const unsigned pot[][2] = {
		{ 1, 2 }, { 2, 1 }, { 2, 2 }, { 4, 4 }, { 8, 2 }, { 1, 64 }, { 256, 1 }, { 64, 16 },
		{ 32, 32 }, { 128, 128 }, { 512, 64 },
	};
	for (const auto &d : pot)
		check_box_identity(rng, d[0], d[1], true);
	for (const auto &d : npot)
		check_box_identity(rng, d[0], d[1], false);

	for (const auto &d : npot)
		check_dimensions_and_constant(d[0], d[1]);
	for (const auto &d : pot)
		check_dimensions_and_constant(d[0], d[1]);

	// Large odd sides: the weights reach about 2^13 per axis, and at 511x511
	// the denominator is 261121, so 32-bit sums would overflow. A constant
	// image is the cheap whole-chain check.
	check_dimensions_and_constant(16383, 3);
	check_dimensions_and_constant(3, 16383);
	check_dimensions_and_constant(511, 511);

	check_last_column_kept();
	check_alpha_weighting();

	if (failures)
	{
		fprintf(stderr, "%u failures\n", failures);
		return 1;
	}
	printf("replacement mip chain: area reduce matches the reference on NPOT sizes and the 2x2 box on POT sizes\n");
	return 0;
}
