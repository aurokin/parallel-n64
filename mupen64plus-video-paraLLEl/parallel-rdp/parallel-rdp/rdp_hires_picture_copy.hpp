// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_common.hpp"
#include "rdp_data_structures.hpp"
#include "texture_keying.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace RDP
{
namespace detail
{
// The renderer upscales no colour image narrower than this
// (Renderer::should_render_upscaled), so no narrower picture can be replaced.
// A pack image is at least as large as the texture it replaces: a pack
// without a 16-bit image this wide has no picture to offer.
constexpr uint32_t HIRES_PICTURE_MIN_WIDTH = 256;

// A game draws a picture larger than TMEM by loading a strip of it and copying
// that strip to the colour image, strip after strip. A pack names the picture
// by the checksum of all its rows, which no single load covers. This follows
// the strips and yields the picture they made up.
//
// Only one shape counts: COPY-mode rectangles of whole 16-bit rows of the
// colour image, each strip following the last without a gap in RDRAM, both
// where it is read and where it is written. A copy that stops early, scrolls
// or skips rows ends up with other texels or another height, so its checksum
// names no picture and the native strips stay as drawn.
//
// The texels are taken when a strip is loaded, as TMEM takes them. What the
// CPU writes to the source afterwards does not change the picture.
class HiresPictureCopy
{
public:
	struct Picture
	{
		uint32_t image_addr = 0; // the colour image the picture was copied to
		uint32_t width = 0;      // of that image, as the game will draw to it
		uint32_t first_row = 0;
		uint32_t height = 0;
		uint32_t checksum = 0;
		// Everything the strips covered. The last bytes may be part of a row.
		uint32_t target = 0, bytes = 0;
	};

	void enable(bool enable)
	{
		enabled_ = enable;
		sources_ = {};
		views_ = {};
		forget();
	}

	bool enabled() const { return enabled_; }
	bool pending() const { return strips_ != 0; }
	uint64_t checksums() const { return checksums_; }

	// Drops the strips seen so far, as when a savestate replaces the texels
	// and the colour image they went to.
	void forget()
	{
		strips_ = 0;
		load_ = {};
	}

	// Every TMEM load, with the state of the tile it goes through. Anything but
	// whole rows loaded in COPY mode only ends the previous load's validity.
	// holds_draws(address, bytes) tells whether RDRAM holds everything drawn into
	// that range so far; texels it does not hold yet make no picture.
	template <typename HoldsDraws>
	void load(const uint8_t *rdram, size_t rdram_size, const LoadTileInfo &info, const TileMeta &tile, bool copy_mode,
	          HoldsDraws &&holds_draws)
	{
		load_ = {};
		if (!enabled_ || !copy_mode || !rdram || info.size != TextureSize::Bpp16 || info.slo || info.tlo)
			return;

		uint32_t bytes = 0, row_bytes = 0, tmem_stride = 0, tmem_bytes = 0;
		if (info.mode == UploadMode::Block)
		{
			bytes = (info.shi + 1) * 2;
			// dxt starts a new line every 2048 / dxt words. Only an exact
			// division keeps every line's word order over the whole load.
			// The tile adds its stride on top at every new line.
			if (!info.thi || 2048 % info.thi || tile.stride)
				return;
			row_bytes = tmem_stride = 2048 / info.thi * 8;
			tmem_bytes = bytes;
		}
		else if (info.mode == UploadMode::Tile)
		{
			row_bytes = ((info.shi >> 2) + 1) * 2;
			bytes = row_bytes * ((info.thi >> 2) + 1);
			// Rows may lie further apart in TMEM: Ocarina of Time loads 640
			// bytes into a stride of 664.
			tmem_stride = tile.stride;
			tmem_bytes = tmem_stride * (info.thi >> 2) + row_bytes;
			if (row_bytes != info.tex_width * 2 || row_bytes > tmem_stride)
				return;
		}
		if (!bytes || tile.offset + tmem_bytes > sizeof(texels_) || ((info.tex_addr | bytes) & 7) || info.tex_addr + bytes > rdram_size)
			return;

		if (!holds_draws(info.tex_addr, bytes))
			return;

		memcpy(texels_.data(), rdram + info.tex_addr, bytes);
		load_.address = info.tex_addr;
		load_.bytes = bytes;
		load_.row_bytes = row_bytes;
		load_.tmem_stride = tmem_stride;
		load_.tmem_offset = tile.offset;
	}

	// The strip a texture rectangle copies, or bytes == 0 when it is none.
	struct Strip
	{
		uint32_t source = 0, target = 0, bytes = 0;
	};
	Strip strip(const TriangleSetup &setup, const AttributeSetup &attr, const TileInfo &tile,
	            StaticRasterizationFlags raster_flags, const ScissorState &scissor,
	            uint32_t image_addr, uint32_t image_width, FBFormat image_format) const
	{
		constexpr StaticRasterizationFlags unhandled = RASTERIZATION_TLUT_BIT | RASTERIZATION_INTERLACE_FIELD_BIT;
		if (!load_.bytes || !(raster_flags & RASTERIZATION_COPY_BIT) || (raster_flags & unhandled) ||
		    image_format != FBFormat::RGBA5551 || image_width < HIRES_PICTURE_MIN_WIDTH)
			return {};
		// The rectangle reads the load from its first texel, one for one.
		const TileMeta &meta = tile.meta;
		const auto holds = [](unsigned mask, unsigned texels) { return !mask || (1u << mask) >= texels; };
		const uint32_t rows_loaded = load_.bytes / load_.row_bytes;
		if (meta.fmt != TextureFormat::RGBA || meta.size != TextureSize::Bpp16 || meta.offset != load_.tmem_offset ||
		    meta.stride != load_.tmem_stride || meta.shift_s || meta.shift_t || !holds(meta.mask_s, image_width) ||
		    !holds(meta.mask_t, rows_loaded) || tile.size.slo || tile.size.tlo)
			return {};
		if (attr.s || attr.t || attr.dsdx != (4 << 21) || attr.dtdy != (1 << 21) || attr.dsdy || attr.dtdx)
			return {};
		// It covers whole rows of the colour image, and the scissor cuts none.
		const uint32_t top = uint32_t(setup.yh) >> 2, rows = (uint32_t(setup.yl) >> 2) + 1 - top;
		if (setup.xh || (setup.yh & 3) || setup.yl < setup.yh || (uint32_t(setup.xl) >> 15) + 1 < image_width ||
		    load_.row_bytes != image_width * 2 || rows > rows_loaded || scissor.xlo ||
		    scissor.xhi < image_width << 2 || scissor.ylo > uint32_t(setup.yh) || scissor.yhi < (top + rows) << 2)
			return {};
		Strip strip;
		strip.source = load_.address;
		strip.target = image_addr + top * image_width * 2;
		strip.bytes = rows * image_width * 2;
		return strip;
	}

	bool extends(const Strip &next) const
	{
		return strips_ && next.bytes && next.source == source_start_ + bytes_ && next.target == target_start_ + bytes_ &&
		       bytes_ + next.bytes <= MAX_BYTES;
	}

	// The strip is drawn next. One that does not extend the copy starts
	// another; the caller has taken the pending picture before.
	void add(const Strip &next, uint32_t image_addr, uint32_t image_width, const StaticRasterizationState &raster)
	{
		if (!extends(next))
		{
			strips_ = 0;
			if (!next.bytes)
				return;
			source_start_ = next.source;
			target_start_ = next.target;
			image_addr_ = image_addr;
			bytes_ = 0;
			raster_ = raster;
			source_ = &claim_source(next.source);
		}
		copy_width_ = image_width;
		source_->store(bytes_, texels_.data(), next.bytes);
		bytes_ += next.bytes;
		strips_++;
	}

	// The game set a colour image. Resident Evil 2 copies through a view 512
	// wide and draws through one 328 wide at the same address; the second is
	// the picture's own width.
	void view(uint32_t addr, uint32_t width)
	{
		if (!enabled_)
			return;
		auto it = std::find_if(views_.begin(), views_.end(), [=](const View &v) { return v.addr == addr; });
		if (it == views_.end())
		{
			it = views_.end() - 1;
			*it = View();
			it->addr = addr;
		}
		if (it->latest != width)
		{
			it->other = it->latest;
			it->latest = width;
		}
		std::rotate(views_.begin(), it, it + 1);
	}

	// Ends the copy. Calls draw(picture) for each width the picture may have
	// until one returns true.
	template <typename Draw>
	bool take(Draw draw)
	{
		const bool complete = strips_ > 1;
		strips_ = 0;
		if (!complete)
			return false;
		source_->end(bytes_);
		uint32_t widths[3] = { 0, 0, copy_width_ };
		for (const View &v : views_)
			if (v.addr == image_addr_)
			{
				widths[0] = v.latest;
				widths[1] = v.other;
			}
		if (widths[0] == copy_width_)
			std::swap(widths[0], widths[1]);
		for (unsigned i = 0; i < 3; i++)
		{
			Picture picture;
			picture.width = widths[i];
			if (picture.width < HIRES_PICTURE_MIN_WIDTH || std::find(widths, widths + i, widths[i]) != widths + i ||
			    (target_start_ - image_addr_) % (picture.width * 2))
				continue;
			picture.image_addr = image_addr_;
			picture.target = target_start_;
			picture.bytes = bytes_;
			picture.first_row = (target_start_ - image_addr_) / (picture.width * 2);
			picture.height = bytes_ / (picture.width * 2);
			if (!picture.height || picture.first_row + picture.height > 1023 || picture.width > 1023)
				continue;
			picture.checksum = source_->checksum(picture.width, picture.height, checksums_);
			if (draw(picture))
				return true;
		}
		return false;
	}

	// The state the first strip was drawn with.
	const StaticRasterizationState &raster() const { return raster_; }

private:
	static constexpr uint32_t MAX_BYTES = 640 * 480 * 2;

	// The texels last copied from one address. A game copies the same picture
	// every frame, so a checksum is kept until a texel differs.
	struct Source
	{
		uint32_t addr = 0xffffffffu;
		uint32_t bytes = 0;
		std::vector<uint8_t> texels; // a power of two long, as the checksum wraps
		struct Key
		{
			uint32_t width = 0, height = 0, checksum = 0;
		};
		std::array<Key, 2> keys = {};

		void store(uint32_t offset, const uint8_t *data, uint32_t size)
		{
			size_t capacity = std::max<size_t>(texels.size(), 1u << 18);
			while (capacity < offset + size)
				capacity *= 2;
			if (capacity != texels.size())
				texels.resize(capacity);
			if (offset + size <= bytes && !memcmp(&texels[offset], data, size))
				return;
			memcpy(&texels[offset], data, size);
			bytes = std::max(bytes, offset + size);
			keys = {};
		}

		// What lies past the end of this copy is from an older one.
		void end(uint32_t size) { bytes = size; }

		uint32_t checksum(uint32_t width, uint32_t height, uint64_t &computed)
		{
			for (const Key &key : keys)
				if (key.width == width && key.height == height)
					return key.checksum;
			computed++;
			keys[1] = keys[0];
			keys[0].width = width;
			keys[0].height = height;
			keys[0].checksum = rice_crc32_wrapped(texels.data(), texels.size(), 0, width, height,
			                                      uint32_t(TextureSize::Bpp16), width * 2);
			return keys[0].checksum;
		}
	};

	Source &claim_source(uint32_t addr)
	{
		auto it = std::find_if(sources_.begin(), sources_.end(), [=](const Source &s) { return s.addr == addr; });
		if (it == sources_.end())
		{
			it = sources_.end() - 1;
			it->addr = addr;
			it->bytes = 0;
			it->keys = {};
		}
		std::rotate(sources_.begin(), it, it + 1);
		return sources_.front();
	}

	struct Load
	{
		uint32_t address = 0, bytes = 0, row_bytes = 0, tmem_stride = 0, tmem_offset = 0;
	};
	struct View
	{
		uint32_t addr = 0xffffffffu, latest = 0, other = 0;
	};

	bool enabled_ = false;
	Load load_;
	std::array<uint8_t, 4096> texels_ = {}; // of load_
	std::array<View, 8> views_ = {};        // most recent first
	std::array<Source, 4> sources_ = {};    // most recent first
	Source *source_ = nullptr;
	uint32_t strips_ = 0, bytes_ = 0;
	uint32_t source_start_ = 0, target_start_ = 0, image_addr_ = 0, copy_width_ = 0;
	StaticRasterizationState raster_ = {};
	uint64_t checksums_ = 0;
};
}
}
