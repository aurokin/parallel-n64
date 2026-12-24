// SPDX-License-Identifier: MIT

#pragma once

#include "texture_keying.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace RDP
{
namespace detail
{
// How far the fill reaches, in texels of the pack's picture. Exporters leave a
// band of up to seven at the edge of 4x pictures; one more is for filtering.
constexpr unsigned HiresEdgeFillTexels = 8;

// Intensity textures are left alone: their colour is often data, such as a mask that
// weighs two other colours, and there black beside white means none.
inline bool hires_edge_fill_applies(TextureFormat format)
{
	return format != TextureFormat::I && format != TextureFormat::IA;
}

// Gives fully transparent texels that are pure white the colour of the nearest
// visible texel (chessboard distance, sides before corners), or of a hidden
// colour that lies between the two. An image editor or
// exporter writes white where a picture has no colour. Alpha stays, so a draw
// that uses it looks the same; one that ignores it, such as an opaque sky, no
// longer shows a light line. Any other hidden colour, and texels further away,
// stay as they are: some packs hide a real picture there. Black stays as well:
// it can be a drawn outline, as on Paper Mario's leaves.
// `rgba` is a w x h RGBA8 picture. Work past the first scan is proportional to
// the texels in reach.
inline void fill_hidden_edge_colours(std::vector<uint8_t> &rgba, unsigned w, unsigned h)
{
	const size_t count = size_t(w) * h;
	uint8_t least = 255, most = 0;
	for (size_t i = 0; i < count; i++)
	{
		const uint8_t alpha = rgba[4 * i + 3];
		least = alpha < least ? alpha : least;
		most = alpha > most ? alpha : most;
	}
	if (least != 0 || most == 0)
		return;

	// The round that reached a texel; visible texels come before all.
	// A border around the picture saves the bounds checks.
	constexpr uint8_t Hidden = 255, Queued = 254, Outside = 253;
	const size_t pitch = size_t(w) + 2;
	std::vector<uint8_t> round(pitch * (size_t(h) + 2), Outside);
	for (unsigned y = 0; y < h; y++)
		for (unsigned x = 0; x < w; x++)
			round[(y + 1) * pitch + x + 1] = rgba[4 * (size_t(y) * w + x) + 3] ? 0 : Hidden;

	// A texel by its place in `round` and in the picture; steps to neighbours likewise.
	struct Texel
	{
		int32_t round, picture;
	};
	const int32_t down = int32_t(pitch), row = int32_t(w);
	const Texel steps[8] = { { -1, -1 }, { 1, 1 }, { -down, -row }, { down, row },
	                         { -down - 1, -row - 1 }, { -down + 1, -row + 1 }, { down - 1, row - 1 }, { down + 1, row + 1 } };

	std::vector<Texel> ring, next;
	std::vector<uint8_t> beside(pitch);
	for (unsigned y = 0; y < h; y++)
	{
		// Whole rows at a time, which compilers vectorize: is a visible texel
		// above, below or level with this column?
		const uint8_t *above = &round[y * pitch], *mid = above + pitch, *below = mid + pitch;
		for (size_t x = 0; x < pitch; x++)
			beside[x] = uint8_t((above[x] == 0) | (mid[x] == 0) | (below[x] == 0));
		for (unsigned x = 0; x < w; x++)
		{
			if (!(beside[x] | beside[x + 1] | beside[x + 2]) || mid[x + 1] != Hidden)
				continue;
			ring.push_back({ int32_t((y + 1) * pitch + x + 1), int32_t(size_t(y) * w + x) });
		}
	}
	for (const Texel &t : ring)
		round[t.round] = Queued;

	for (unsigned r = 1; r <= HiresEdgeFillTexels && !ring.empty(); r++)
	{
		next.clear();
		for (const Texel &t : ring)
		{
			bool filled = false;
			for (const Texel &step : steps)
			{
				const Texel n = { t.round + step.round, t.picture + step.picture };
				if (!filled && round[n.round] < r)
				{
					uint8_t *own = &rgba[4 * size_t(t.picture)];
					if (own[0] == 255 && own[1] == 255 && own[2] == 255)
						std::copy_n(&rgba[4 * size_t(n.picture)], 3, own);
					filled = true;
				}
				else if (round[n.round] == Hidden)
				{
					round[n.round] = Queued;
					next.push_back(n);
				}
			}
			round[t.round] = uint8_t(r);
		}
		ring.swap(next);
	}
}
} // namespace detail
} // namespace RDP
