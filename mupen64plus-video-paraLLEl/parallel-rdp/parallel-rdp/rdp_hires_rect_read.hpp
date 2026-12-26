// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_data_structures.hpp"
#include "rdp_hires_compat_view.hpp"
#include <algorithm>

namespace RDP
{
namespace detail
{
// The texels a texture rectangle reads, and the texture key made over them.
//
// Many games end the tile of a texture rectangle one texel too far: a strip of
// six rows gets a tile of seven. The seventh row is loaded but never shown, and
// belongs to whatever follows the strip in memory. Where the tile's mask ends
// it earlier (a strip of 16 rows) that is harmless, but any other strip is keyed
// over a row that is not part of the picture, and a pack that holds the strip
// at its own size is missed. So a draw whose key is not in the pack is looked up
// once more at the size it reads, if the tile is exactly one texel larger.
//
// The rectangle reads the texels that key covers and no others, so what the
// key finds shows all of them.

// The smallest and largest S and T of a rectangle's native samples (S10.5,
// before the tile shift), as tex_rect_native_st_bounds() in
// tex_rect_replaced_clamp.h gives them.
struct HiresRectRead
{
	int32_t lo[2] = {};
	int32_t hi[2] = {};
	// The native filter also reads the texel after a fractional coordinate.
	bool bilinear = false;
	bool valid = false;
};

inline HiresRectRead hires_rect_read(const TriangleSetup &setup, const AttributeSetup &attr,
                                     StaticRasterizationFlags flags)
{
	HiresRectRead read;
	if (flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_PERSPECTIVE_CORRECT_BIT))
		return read;
	const bool copy = (flags & RASTERIZATION_COPY_BIT) != 0;
	const bool aa = (flags & RASTERIZATION_AA_BIT) != 0;

	// Edges in quarter pixels. Copy mode's right and bottom edges are inclusive.
	// Without anti-aliasing a pixel is drawn if its corner is inside, with it if any part is.
	const int32_t xh = setup.xh >> 13, xl = setup.xl >> 13;
	const int32_t yh = setup.yh, yl = setup.yl;
	const auto first = [&](int32_t edge) { return (edge + (copy || aa ? 0 : 3)) >> 2; };
	const auto last = [&](int32_t edge) { return copy ? edge >> 2 : ((edge + 3) >> 2) - 1; };
	const int32_t x0 = first(xh), y0 = first(yh), y1 = last(yl);
	int32_t x1 = last(xl);
	if (x1 < x0 || y1 < y0)
		return read;
	// The second texel of a pipelined pair is the next pixel's.
	if (!copy && (flags & RASTERIZATION_USES_PIPELINED_TEXEL1_BIT))
		x1++;

	// Coordinates in S10.21. S and T belong to the left edge itself and to the
	// first line's top. Copy mode steps four pixels at a time from a whole pixel.
	const auto axis = [&](unsigned i, int32_t origin, int32_t dx, int32_t dy) {
		const auto at = [&](int32_t x, int32_t y) {
			const int64_t along = copy ? int64_t(dx) * (x - (xh >> 2)) / 4 : (int64_t(dx) * (4 * x - xh)) >> 2;
			return int32_t((int64_t(origin) + along + int64_t(dy) * (y - (yh >> 2))) >> 16);
		};
		const int32_t corners[4] = { at(x0, y0), at(x1, y0), at(x0, y1), at(x1, y1) };
		read.lo[i] = *std::min_element(corners, corners + 4);
		read.hi[i] = *std::max_element(corners, corners + 4);
	};
	axis(0, attr.s, attr.dsdx, attr.dsde);
	axis(1, attr.t, attr.dtdx, attr.dtde);
	read.bilinear = !copy && (flags & RASTERIZATION_SAMPLE_MODE_BIT) != 0;
	read.valid = true;
	return read;
}

// The part of `view` the rectangle reads, if it starts at the tile's corner and
// the view is exactly one texel wider, higher or both. False otherwise.
inline bool hires_rect_read_view(const HiresRectRead &read, const TileMeta &meta, const TileSize &size,
                                 const HiresCompatView &view, HiresCompatView &out)
{
	if (!read.valid)
		return false;
	const auto trim = [&](unsigned i, uint32_t shift, uint32_t origin, uint32_t extent, uint32_t &trimmed) {
		const auto tile_relative = [&](int32_t coord) {
			// As shift_coord() in texture.h.
			coord = std::min(std::max(coord, -0x8000), 0x7fff);
			coord = shift < 11 ? coord >> shift : int32_t(int16_t(uint32_t(coord) << (16 - shift)));
			return coord - int32_t(origin << 3);
		};
		if (tile_relative(read.lo[i]) >> 5 != 0)
			return false;
		const int32_t end = ((tile_relative(read.hi[i]) + (read.bilinear ? 31 : 0)) >> 5) + 1;
		// Past the view, the tile repeats: all of it is read.
		trimmed = std::min(uint32_t(end), extent);
		return trimmed == extent || trimmed + 1 == extent;
	};
	uint32_t width = 0, height = 0;
	if (!trim(0, meta.shift_s, size.slo, view.width, width) || !trim(1, meta.shift_t, size.tlo, view.height, height) ||
	    (width == view.width && height == view.height))
		return false;
	out = view;
	out.width = width;
	out.height = height;
	return true;
}

// What the lookup at the size read gave for a tile's load, so that a texture the
// pack does not have is hashed at that size once per load and not at every draw.
// `tile_checksum64` is the key of the whole tile, which each draw makes anyway.
struct HiresRectReadMemo
{
	bool matches(uint64_t tile_checksum64, uint16_t formatsize, const HiresCompatView &tile_view,
	             const HiresCompatView &read_view) const
	{
		return known_ && checksum_ == tile_checksum64 && formatsize_ == formatsize && address_ == tile_view.address &&
		       stride_ == tile_view.row_stride && width_ == tile_view.width && height_ == tile_view.height &&
		       read_width_ == read_view.width && read_height_ == read_view.height;
	}

	void store(uint64_t tile_checksum64, uint16_t formatsize, const HiresCompatView &tile_view,
	           const HiresCompatView &read_view, bool found)
	{
		known_ = true;
		found_ = found;
		checksum_ = tile_checksum64;
		formatsize_ = formatsize;
		address_ = tile_view.address;
		stride_ = tile_view.row_stride;
		width_ = tile_view.width;
		height_ = tile_view.height;
		read_width_ = read_view.width;
		read_height_ = read_view.height;
	}

	bool found() const { return found_; }

private:
	uint64_t checksum_ = 0;
	uint32_t address_ = 0;
	uint32_t stride_ = 0;
	uint32_t width_ = 0, height_ = 0;
	uint32_t read_width_ = 0, read_height_ = 0;
	uint16_t formatsize_ = 0;
	bool known_ = false;
	bool found_ = false;
};
}
}
