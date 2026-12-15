// SPDX-License-Identifier: MIT
//
// A native-LOD scene whose texture coordinates cross the 16-bit wrap inside a
// primitive. It is plain data (RDRAM contents and RDP command words) so the
// lavapipe test and out-of-tree reference replays draw exactly the same thing.
//
// Every band is a non-perspective, 2-cycle, TEX_LOD_EN textured rectangle
// (a triangle with a vertical major edge) over a two-level mip chain:
// - level 0 (tile 0): 32x32 RGBA16, every texel red (31, 0, 0);
// - level 1 (tile 1): 16x16 RGBA16, every texel green (0, 31, 0).
// Cycle 0 combines (TEXEL1 - TEXEL0) * LOD_FRACTION + TEXEL0 and cycle 1
// passes it on, so a pixel's red falls and its green rises with the LOD
// fraction, and a pixel that takes the last level ("distant") is pure green.
//
// The texture coordinate is the top 16 bits (s10.5) of the RDP's 32-bit S or T
// accumulator. When it steps past 0x7fff it continues at 0x8000 (-1024
// texels). Whether the LOD unit sees that step as one small difference or as a
// difference near 2^16 is the question the scene asks.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace native_lod_wrap
{
constexpr size_t RDRAM_SIZE = 8 * 1024 * 1024;
constexpr uint32_t LEVEL0_ADDR = 0x100000;
constexpr uint32_t LEVEL1_ADDR = 0x101000;
constexpr uint32_t FB_ADDR = 0x200000;
constexpr unsigned FB_WIDTH = 320;
constexpr unsigned FB_HEIGHT = 240;
constexpr unsigned BAND_X = 16; // left edge of every band, native pixels
constexpr unsigned BAND_W = 64;
constexpr unsigned BAND_H = 8;
constexpr unsigned BAND_GAP = 4;
constexpr uint32_t BACKGROUND = 0x0000ffffu; // opaque blue, RGBA8888

// Coordinates and steps are in s10.5 units (1/32 texel). S and T are the values
// on the major edge at the top row; DsDy and DtDy are also the edge steps.
struct Band
{
	const char *name;
	bool left_major;
	double s0, ds_dx, ds_dy;
	double t0, dt_dy;
	const char *what;
};

// The wrap sits halfway across (or down) each wrapping band.
inline std::vector<Band> bands()
{
	return {
		{ "s-wrap-lod0", true, 32768.0 - 32.0 * 32, 32.0, 0.0, 0.0, 0.0,
		  "S steps one texel per pixel (LOD 0) and wraps at u=32" },
		{ "s-wrap-lodfrac", true, 32768.0 - 48.0 * 32, 48.0, 0.0, 0.0, 0.0,
		  "S steps 1.5 texels per pixel (LOD fraction 0x80) and wraps at u=32" },
		{ "s-wrap-right-major", false, -32768.0 + 32.0 * 32, 32.0, 0.0, 0.0, 0.0,
		  "spans run right to left; S falls one texel per pixel and wraps at u=32" },
		{ "t-wrap-rows", true, 0.0, 32.0, 0.0, 32768.0 - 32.0 * 4, 32.0,
		  "T steps one texel per row and wraps at row 4" },
		{ "control-no-wrap", true, 0.0, 32.0, 0.0, 0.0, 0.0, "S steps one texel per pixel from 0" },
	};
}

inline unsigned band_y(size_t index)
{
	return BAND_GAP + unsigned(index) * (BAND_H + BAND_GAP);
}

inline uint16_t rgba16(unsigned r, unsigned g, unsigned b)
{
	return uint16_t((r << 11) | (g << 6) | (b << 1) | 1u);
}

// RDRAM holds big-endian halfwords in host-order 32-bit words.
inline void write16(uint8_t *rdram, uint32_t addr, uint16_t value)
{
	memcpy(rdram + (addr ^ 2u), &value, sizeof(value));
}

inline void init_rdram(uint8_t *rdram)
{
	memset(rdram, 0, RDRAM_SIZE);
	for (unsigned i = 0; i < 32 * 32; i++)
		write16(rdram, LEVEL0_ADDR + 2 * i, rgba16(31, 0, 0));
	for (unsigned i = 0; i < 16 * 16; i++)
		write16(rdram, LEVEL1_ADDR + 2 * i, rgba16(0, 31, 0));
}

inline int32_t fixed16(double v)
{
	return int32_t(std::llround(v * 65536.0));
}

using Command = std::vector<uint32_t>;

// Texture triangle (0x0a) covering BAND_W x BAND_H at (BAND_X, y0), max_level 1, tile 0.
inline Command triangle(const Band &b, unsigned y0)
{
	const uint32_t yh = y0 << 2, yl = (y0 + BAND_H) << 2;
	const uint32_t left = BAND_X << 16, right = (BAND_X + BAND_W) << 16;
	// The major edge (H) is the left edge for a left-major triangle, else the right.
	const uint32_t xh = b.left_major ? left : right;
	const uint32_t xl = b.left_major ? right : left;
	const auto hi = [](int32_t v) { return uint32_t(v) >> 16; };
	const auto lo = [](int32_t v) { return uint32_t(v) & 0xffffu; };
	const int32_t s = fixed16(b.s0), t = fixed16(b.t0), w = fixed16(32767.0);
	const int32_t dsdx = fixed16(b.ds_dx), dtdx = 0, dwdx = 0;
	const int32_t dsde = fixed16(b.ds_dy), dtde = fixed16(b.dt_dy), dwde = 0;
	const int32_t dsdy = dsde, dtdy = dtde, dwdy = 0;
	const uint32_t max_level = 1, tile = 0;
	return {
		(0x0au << 24) | (b.left_major ? 1u << 23 : 0u) | (max_level << 19) | (tile << 16) | (yl & 0x3fffu),
		((yl & 0x3fffu) << 16) | (yh & 0x3fffu),
		xl, 0, xh, 0, xl, 0,
		(hi(s) << 16) | hi(t), hi(w) << 16, (hi(dsdx) << 16) | hi(dtdx), hi(dwdx) << 16,
		(lo(s) << 16) | lo(t), lo(w) << 16, (lo(dsdx) << 16) | lo(dtdx), lo(dwdx) << 16,
		(hi(dsde) << 16) | hi(dtde), hi(dwde) << 16, (hi(dsdy) << 16) | hi(dtdy), hi(dwdy) << 16,
		(lo(dsde) << 16) | lo(dtde), lo(dwde) << 16, (lo(dsdy) << 16) | lo(dtdy), lo(dwdy) << 16,
	};
}

inline std::vector<Command> commands()
{
	const uint32_t rgba = 0, b16 = 2, b32 = 3;
	std::vector<Command> c;
	c.push_back({ (0x3fu << 24) | (rgba << 21) | (b32 << 19) | (FB_WIDTH - 1), FB_ADDR });    // SetColorImage
	c.push_back({ 0x2du << 24, ((FB_WIDTH << 2) << 12) | (FB_HEIGHT << 2) });                  // SetScissor
	c.push_back({ (0x2fu << 24) | (3u << 20), 0 });                                            // SetOtherModes: fill
	c.push_back({ 0x37u << 24, BACKGROUND });                                                  // SetFillColor
	c.push_back({ (0x36u << 24) | (((FB_WIDTH - 1) << 2) << 12) | ((FB_HEIGHT - 1) << 2), 0 }); // FillRectangle
	c.push_back({ 0x27u << 24, 0 });                                                           // SyncPipe

	// Level 0 to TMEM 0 (line 8 words), level 1 to TMEM 256 (line 4 words).
	struct Level
	{
		uint32_t addr, dim, tmem, mask, shift;
	};
	const Level levels[2] = { { LEVEL0_ADDR, 32, 0, 5, 0 }, { LEVEL1_ADDR, 16, 256, 4, 1 } };
	for (const Level &l : levels)
	{
		const uint32_t line = l.dim * 2 / 8, hi = (l.dim - 1) << 2;
		c.push_back({ (0x3du << 24) | (rgba << 21) | (b16 << 19) | (l.dim - 1), l.addr });         // SetTextureImage
		c.push_back({ (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9) | l.tmem, 7u << 24 }); // SetTile 7
		c.push_back({ 0x31u << 24, 0 });                                                            // SyncLoad
		c.push_back({ 0x34u << 24, (7u << 24) | (hi << 12) | hi });                                 // LoadTile 7
		c.push_back({ 0x27u << 24, 0 });                                                            // SyncPipe
	}
	// Tiles 0 and 1: wrap on their own size, no clamp or mirror; tile 1 halves S and T.
	for (uint32_t tile = 0; tile < 2; tile++)
	{
		const Level &l = levels[tile];
		const uint32_t line = l.dim * 2 / 8, hi = (l.dim - 1) << 2;
		c.push_back({ (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9) | l.tmem,
		              (tile << 24) | (l.mask << 14) | (l.shift << 10) | (l.mask << 4) | l.shift });
		c.push_back({ 0x32u << 24, (tile << 24) | (hi << 12) | hi });                               // SetTileSize
	}
	c.push_back({ 0x28u << 24, 0 });                                                            // SyncTile

	// SetOtherModes: 2-cycle, TEX_LOD_EN, no perspective, point sampling,
	// bi_lerp 0/1 (else the texture unit colour-converts), no dither. Blender
	// muxes all 0 and no force_blend.
	c.push_back({ (0x2fu << 24) | (1u << 20) | (1u << 16) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), 0 });
	// SetCombine. Cycle 0: RGB (TEXEL1 - TEXEL0) * LOD_FRACTION + TEXEL0, alpha 1.
	// Cycle 1: RGB and alpha COMBINED.
	c.push_back({ (0x3cu << 24) | (2u << 20) | (13u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (1u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (6u << 9) |
	              (0u << 6) | (7u << 3) | 0u });
	const std::vector<Band> list = bands();
	for (size_t i = 0; i < list.size(); i++)
		c.push_back(triangle(list[i], band_y(i)));
	c.push_back({ 0x29u << 24, 0 });                                                            // SyncFull
	return c;
}

struct RGBA8
{
	uint8_t r, g, b, a;
	bool operator==(const RGBA8 &o) const
	{
		return r == o.r && g == o.g && b == o.b;
	}
	bool operator!=(const RGBA8 &o) const
	{
		return !(*this == o);
	}
};

// One RGBA8888 framebuffer pixel from RDRAM (host-order 32-bit words).
inline RGBA8 pixel(const uint8_t *rdram, unsigned x, unsigned y)
{
	uint32_t word;
	memcpy(&word, rdram + FB_ADDR + 4 * (y * FB_WIDTH + x), sizeof(word));
	return { uint8_t(word >> 24), uint8_t(word >> 16), uint8_t(word >> 8), uint8_t(word) };
}

// A band's most common colour, and the pixels (column u, row v, both from the
// band's top-left corner) that differ from it. Undrawn pixels count as outliers.
struct BandResult
{
	RGBA8 mode = {};
	struct Outlier
	{
		unsigned u, v;
		RGBA8 c;
	};
	std::vector<Outlier> outliers;
};

inline BandResult analyse(const uint8_t *rdram, size_t index)
{
	const unsigned y0 = band_y(index);
	std::vector<std::pair<RGBA8, unsigned>> counts;
	for (unsigned v = 0; v < BAND_H; v++)
		for (unsigned u = 0; u < BAND_W; u++)
		{
			const RGBA8 c = pixel(rdram, BAND_X + u, y0 + v);
			bool found = false;
			for (auto &e : counts)
				if (e.first == c)
				{
					e.second++;
					found = true;
					break;
				}
			if (!found)
				counts.push_back({ c, 1 });
		}
	BandResult r;
	unsigned best = 0;
	for (auto &e : counts)
		if (e.second > best)
		{
			best = e.second;
			r.mode = e.first;
		}
	for (unsigned v = 0; v < BAND_H; v++)
		for (unsigned u = 0; u < BAND_W; u++)
		{
			const RGBA8 c = pixel(rdram, BAND_X + u, y0 + v);
			if (c != r.mode)
				r.outliers.push_back({ u, v, c });
		}
	return r;
}
}
