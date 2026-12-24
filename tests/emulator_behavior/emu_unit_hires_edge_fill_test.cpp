// SPDX-License-Identifier: MIT
//
// The colour under transparent texels beside visible ones (rdp_hires_edge_fill.hpp),
// against a search for the nearest visible texel.
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_edge_fill.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

using namespace RDP::detail;

namespace
{
unsigned failures;

void check(bool condition, const char *message)
{
	if (!condition && failures++ < 20)
		fprintf(stderr, "FAIL: %s\n", message);
}

struct Picture
{
	unsigned w, h;
	std::vector<uint8_t> rgba;
	Picture(unsigned w_, unsigned h_) : w(w_), h(h_), rgba(size_t(w_) * h_ * 4, 255) {}
	uint8_t *at(unsigned x, unsigned y) { return &rgba[4 * (size_t(y) * w + x)]; }
};

// A sky tile as an exporter leaves it: a 7-texel white band at two edges.
void band_takes_the_edge_colour()
{
	Picture p(256, 256);
	for (unsigned y = 0; y < p.h; y++)
	{
		for (unsigned x = 0; x < p.w; x++)
		{
			uint8_t *t = p.at(x, y);
			if (x < 249 && y < 249)
				t[0] = uint8_t(x), t[1] = uint8_t(y), t[2] = 160;
			else
				t[3] = 0;
		}
	}
	fill_hidden_edge_colours(p.rgba, p.w, p.h);
	bool colours = true, alphas = true;
	for (unsigned y = 0; y < p.h; y++)
	{
		for (unsigned x = 0; x < p.w; x++)
		{
			const uint8_t *t = p.at(x, y);
			alphas = alphas && t[3] == (x < 249 && y < 249 ? 255 : 0);
			colours = colours && t[2] == 160;
		}
	}
	check(alphas, "the fill changed an alpha");
	check(colours, "part of the band kept its white");
	check(p.at(255, 100)[0] == 248 && p.at(255, 100)[1] == 100, "the band does not continue its row");
	check(p.at(100, 255)[0] == 100 && p.at(100, 255)[1] == 248, "the band does not continue its column");
}

// Every white hidden texel in reach takes the colour of a visible
// texel at the least distance; everything else is untouched.
void nearest_visible_texel_wins(unsigned w, unsigned h, unsigned visible_per_mille, std::mt19937 &rng)
{
	Picture p(w, h);
	for (size_t i = 0; i < size_t(w) * h; i++)
	{
		const bool visible = rng() % 1000 < visible_per_mille;
		for (unsigned c = 0; c < 3; c++)
			p.rgba[4 * i + c] = visible ? uint8_t(1 + rng() % 254) : 255;
		p.rgba[4 * i + 3] = visible ? uint8_t(1 + rng() % 255) : 0;
	}
	Picture before = p;
	fill_hidden_edge_colours(p.rgba, w, h);
	for (unsigned y = 0; y < h; y++)
	{
		for (unsigned x = 0; x < w; x++)
		{
			unsigned best = ~0u;
			for (unsigned v = 0; v < h; v++)
				for (unsigned u = 0; u < w; u++)
					if (before.at(u, v)[3])
						best = std::min(best, unsigned(std::max(std::abs(int(u) - int(x)), std::abs(int(v) - int(y)))));
			const uint8_t *got = p.at(x, y), *old = before.at(x, y);
			check(got[3] == old[3], "an alpha changed");
			bool match = false;
			if (best == 0 || best > HiresEdgeFillTexels)
				match = std::equal(got, got + 3, old);
			else
				for (unsigned v = 0; v < h && !match; v++)
					for (unsigned u = 0; u < w && !match; u++)
						match = before.at(u, v)[3] && std::equal(got, got + 3, before.at(u, v)) &&
						        unsigned(std::max(std::abs(int(u) - int(x)), std::abs(int(v) - int(y)))) == best;
			check(match, best == 0 ? "a visible texel changed" : best > HiresEdgeFillTexels ?
			      "a texel out of reach changed" : "a texel did not take a nearest visible colour");
		}
	}
}

// A picture hidden beside a visible one stays, black outlines too, and the white
// beyond it takes its colour from there.
void hidden_picture_stays(uint8_t r, uint8_t g, uint8_t b)
{
	Picture p(12, 1);
	const uint8_t visible[4] = { 10, 20, 30, 255 }, hidden[4] = { r, g, b, 0 };
	std::copy_n(visible, 4, p.at(0, 0));
	std::copy_n(hidden, 4, p.at(1, 0));
	std::copy_n(hidden, 4, p.at(2, 0));
	for (unsigned x = 3; x < p.w; x++)
		p.at(x, 0)[3] = 0;
	fill_hidden_edge_colours(p.rgba, p.w, p.h);
	check(std::equal(hidden, hidden + 4, p.at(2, 0)), "a hidden picture was painted over");
	check(std::equal(hidden, hidden + 4, p.at(8, 0)), "white in reach kept its colour");
	check(p.at(9, 0)[0] == 255, "white out of reach changed");
}
} // namespace

int main()
{
	band_takes_the_edge_colour();
	hidden_picture_stays(90, 80, 70);
	hidden_picture_stays(0, 0, 0);
	std::mt19937 rng(64);
	for (const unsigned density : { 0u, 2u, 20u, 300u, 1000u })
		for (const auto &size : { std::pair<unsigned, unsigned>{ 40, 27 }, { 1, 50 }, { 50, 1 }, { 1, 1 } })
			nearest_visible_texel_wins(size.first, size.second, density, rng);
	if (failures)
		fprintf(stderr, "%u failures\n", failures);
	return failures ? 1 : 0;
}
