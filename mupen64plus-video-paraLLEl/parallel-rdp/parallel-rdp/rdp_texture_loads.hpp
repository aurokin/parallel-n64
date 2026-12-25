// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_data_structures.hpp"
#include "rdp_hires_load_origin_policy.hpp"
#include "texture_keying.hpp"
#include <algorithm>
#include <cstddef>
#include <cstring>

// Which texture load each tile's TMEM came from. A savestate holds it, so that
// a load finds the pack images of the textures in TMEM again. It is followed
// with and without a pack: a pack must not change a state.
namespace RDP
{
namespace detail
{
struct TextureLoad
{
	LoadTileInfo info = {};
	// The descriptor the load was made through.
	uint32_t offset = 0;
	uint32_t stride = 0;
	TextureFormat fmt = TextureFormat::RGBA;
	TextureSize size = TextureSize::Bpp4;
	uint8_t palette = 0;
	// Of a load too large for one pass: where this part's rows begin, in bytes.
	uint32_t row_offset = 0;
	// Texels from one row to the next in RDRAM, as the RDP walks them.
	uint32_t rdram_pitch = 0;

	TileMeta meta() const
	{
		TileMeta m;
		m.offset = offset;
		m.stride = stride;
		m.fmt = fmt;
		m.size = size;
		m.palette = palette;
		return m;
	}

	uint32_t width() const
	{
		return (info.mode == UploadMode::Block ? info.shi - info.slo + 1 : (info.shi >> 2) - (info.slo >> 2) + 1) & 0xfff;
	}
	uint32_t height() const
	{
		return info.mode == UploadMode::Block ? 1 : (info.thi >> 2) - (info.tlo >> 2) + 1;
	}
	uint32_t source_address() const
	{
		const uint32_t x = info.mode == UploadMode::Block ? info.slo : info.slo >> 2;
		const uint32_t y = info.mode == UploadMode::Block ? info.tlo : info.tlo >> 2;
		return info.tex_addr + ((info.tex_width * y + x) << (unsigned(info.size) - 1));
	}
	uint32_t row_bytes() const { return rdram_pitch << (unsigned(info.size) - 1); }
	uint32_t tmem_address() const { return (offset + row_offset) & 0xfff; }

	// TMEM the load wrote at most, from tmem_address().
	uint32_t span_bytes() const
	{
		const uint32_t row = width() << (unsigned(info.size) - 1);
		uint32_t bytes = (height() - 1) * stride + row;
		// A palette entry fills eight bytes.
		if (info.mode == UploadMode::TLUT)
			bytes = std::max(bytes, width() * height() * 4 << (unsigned(info.size) - 1));
		return std::min(std::max(bytes, 8u), 0x1000u);
	}
};

// Whether RDRAM still holds what the load put into TMEM. Games stream textures
// through one buffer, and a key made from the next one would name its image.
// False also for loads this does not follow: YUV and a tile of another size than
// the image. `tmem` is the renderer's, whose words are in host order.
inline bool texture_load_matches(const TextureLoad &load, const uint8_t *tmem, const uint8_t *rdram, size_t rdram_size)
{
	if (load.info.mode == UploadMode::TLUT || load.info.size != load.size || load.fmt == TextureFormat::YUV ||
	    load.size == TextureSize::Bpp4)
		return false;
	uint8_t expected[0x1000] = {};
	bool written[0x1000 / 4] = {};
	const bool block = load.info.mode == UploadMode::Block;
	const uint32_t groups = ((load.width() << (unsigned(load.size) - 1)) + 7) >> 3;
	for (uint32_t y = 0; y < load.height(); y++)
	{
		for (uint32_t x = 0; x < groups; x++)
		{
			// LoadBlock counts its rows by dT per eight bytes, in THI.
			const uint32_t row = block ? (x * load.info.thi) >> 11 : y;
			const uint32_t from = load.source_address() + y * load.row_bytes() + x * 8;
			// Odd rows swap the two words of an eight-byte group of TMEM. 32-bit
			// texels fill four bytes in each half: red and green low, the rest high.
			const uint32_t to = (load.tmem_address() + row * load.stride) & 0xff8;
			for (uint32_t i = 0; i < 8; i++)
			{
				const uint32_t at = load.size == TextureSize::Bpp32 ?
					((to + ((x * 4) ^ (row & 1) * 4) + (i >> 2) * 2 + (i & 1)) & 0x7ff) + (i & 2) * 0x400 :
					(to + x * 8 + (i ^ (row & 1) * 4)) & 0xfff;
				expected[at] = wrapped_read_u8(rdram, rdram_size, (from + i) ^ 3);
				written[at >> 2] = true;
			}
		}
	}
	for (uint32_t i = 0; i < 0x1000; i++)
		if (written[i >> 2] && expected[i] != tmem[i ^ 3])
			return false;
	return true;
}

class TextureLoads
{
public:
	struct Tile
	{
		TextureLoad load;
		// TMEM at the tile's offset is this load's.
		bool known = false;
		// The tile was at that offset when the load was made, so that the
		// load's own key names its image. Else only a draw can key it.
		bool bound = false;
	};
	static constexpr unsigned MaxResident = 32;
	// Eight words a load.
	static constexpr size_t savestate_size = (Limits::MaxNumTiles + MaxResident) * 32;

	void clear() { *this = {}; }
	const Tile &tile(unsigned i) const { return tiles[i]; }
	unsigned resident_count() const { return count; }
	const TextureLoad &resident(unsigned i) const { return loads[i]; }

	// SetTile, before `current` takes the new descriptor.
	void tile_set(unsigned index, const TileInfo (&current)[Limits::MaxNumTiles], uint32_t offset)
	{
		if (current[index].meta.offset == offset)
			return;
		tiles[index] = {};
		for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
		{
			if (i != index && current[i].meta.offset == offset && tiles[i].known && tiles[i].load.info.tex_addr)
			{
				tiles[index].load = tiles[i].load;
				tiles[index].known = true;
				return;
			}
		}
		for (unsigned i = 0; i < count; i++)
		{
			if (loads[i].offset == offset)
			{
				tiles[index].load = loads[i];
				tiles[index].known = true;
				return;
			}
		}
	}

	// Before a load through a tile at this offset, also one the renderer rejects.
	void load_begin(const TileInfo (&current)[Limits::MaxNumTiles], uint32_t offset)
	{
		for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
			tiles[i].bound = tiles[i].bound && current[i].meta.offset != offset;
	}

	// A load through tile `index`, whose descriptor it carries.
	void loaded(unsigned index, const TileInfo (&current)[Limits::MaxNumTiles], const TextureLoad &load)
	{
		const uint32_t begin = load.tmem_address(), bytes = load.span_bytes();
		const bool palette = load.info.mode == UploadMode::TLUT;
		for (unsigned i = 0; i < Limits::MaxNumTiles; i++)
		{
			if (i == index || current[i].meta.offset == load.offset)
			{
				tiles[i].load = load;
				tiles[i].known = true;
				tiles[i].bound = !palette && load.width() && load.height();
			}
			else if (tiles[i].known && overlaps(begin, bytes, current[i]))
				tiles[i] = {};
		}

		end_resident(begin, bytes);
		// 32-bit texels lie in both halves of TMEM, which one span does not
		// describe: such a load only ends others.
		if (load.size == TextureSize::Bpp32 || load.info.size == TextureSize::Bpp32)
			end_resident(begin ^ 0x800, bytes);
		else if (!palette && begin == load.offset)
		{
			if (count == MaxResident)
				std::copy(loads + 1, loads + count--, loads);
			loads[count++] = load;
		}
	}

	void save(uint8_t *out) const
	{
		memset(out, 0, savestate_size);
		for (unsigned i = 0; i < Limits::MaxNumTiles; i++, out += 32)
			if (tiles[i].known)
				put(out, tiles[i].load, tiles[i].bound);
		for (unsigned i = 0; i < count; i++, out += 32)
			put(out, loads[i], false);
	}

	// Null: a state without them. A damaged record counts as none.
	void restore(const uint8_t *in)
	{
		clear();
		if (!in)
			return;
		for (unsigned i = 0; i < Limits::MaxNumTiles; i++, in += 32)
			tiles[i].known = take(in, tiles[i].load, tiles[i].bound);
		for (unsigned i = 0; i < MaxResident; i++, in += 32)
		{
			bool bound;
			count += take(in, loads[count], bound);
		}
	}

private:
	Tile tiles[Limits::MaxNumTiles];
	// Loads whose texels are still whole in TMEM, oldest first. A tile can be
	// set to one after every tile that described it has moved on.
	TextureLoad loads[MaxResident];
	unsigned count = 0;

	static bool overlaps(uint32_t begin, uint32_t bytes, const TileInfo &tile)
	{
		const TileSize &s = tile.size;
		uint32_t rows = 1;
		if ((s.shi >> 2) >= (s.slo >> 2) && (s.thi >> 2) >= (s.tlo >> 2) && (((s.shi >> 2) - (s.slo >> 2) + 1) & 0xfff))
			rows = (s.thi >> 2) - (s.tlo >> 2) + 1;
		if (tile.meta.mask_t)
			rows = std::min(rows, 1u << tile.meta.mask_t);
		return hires_tmem_spans_overlap(begin, bytes, tile.meta.offset & 0xfff,
		                                std::min(rows * std::max(tile.meta.stride, 8u), 0x1000u), 0x1000);
	}

	void end_resident(uint32_t begin, uint32_t bytes)
	{
		unsigned kept = 0;
		for (unsigned i = 0; i < count; i++)
			if (!hires_tmem_spans_overlap(begin, bytes, loads[i].offset, loads[i].span_bytes(), 0x1000))
				loads[kept++] = loads[i];
		count = kept;
	}

	static void put(uint8_t *out, const TextureLoad &l, bool bound)
	{
		const uint32_t words[8] = {
			l.info.tex_addr,
			l.info.tex_width | uint32_t(l.info.mode) << 16 | uint32_t(l.info.fmt) << 20 | uint32_t(l.info.size) << 24,
			uint32_t(l.info.slo) | uint32_t(l.info.shi) << 16,
			uint32_t(l.info.tlo) | uint32_t(l.info.thi) << 16,
			l.offset | l.stride << 16,
			uint32_t(l.fmt) | uint32_t(l.size) << 4 | uint32_t(l.palette) << 8 | 1u << 16 | uint32_t(bound) << 17,
			l.row_offset,
			l.rdram_pitch,
		};
		for (uint32_t w : words)
			for (unsigned i = 0; i < 4; i++)
				*out++ = uint8_t(w >> (8 * i));
	}

	static bool take(const uint8_t *in, TextureLoad &l, bool &bound)
	{
		uint32_t w[8];
		for (uint32_t &word : w)
		{
			word = uint32_t(in[0]) | uint32_t(in[1]) << 8 | uint32_t(in[2]) << 16 | uint32_t(in[3]) << 24;
			in += 4;
		}
		bound = false;
		l = {};
		const uint32_t mode = (w[1] >> 16) & 15, fmt = (w[1] >> 20) & 15, size = w[1] >> 24;
		TextureLoad r;
		r.info.tex_addr = w[0] & 0xffffff;
		r.info.tex_width = w[1] & 0xffff;
		r.info.slo = uint16_t(w[2]);
		r.info.shi = uint16_t(w[2] >> 16);
		r.info.tlo = uint16_t(w[3]);
		r.info.thi = uint16_t(w[3] >> 16);
		r.offset = w[4] & 0xffff;
		r.stride = w[4] >> 16;
		r.palette = (w[5] >> 8) & 0xff;
		r.row_offset = w[6];
		r.rdram_pitch = w[7];
		if (!(w[5] >> 16 & 1) || mode > uint32_t(UploadMode::Block) || fmt > 7 ||
		    size == 0 || size > uint32_t(TextureSize::Bpp32) || (w[5] & 15) > 7 ||
		    (w[5] >> 4 & 15) > uint32_t(TextureSize::Bpp32) || r.offset > 0xfff || r.stride > 0xfff || r.palette > 15 ||
		    r.info.tex_width > 0x1000 || r.rdram_pitch > 0x1000 || r.row_offset > 0x1000 * 1024 ||
		    r.info.slo > 0xfff || r.info.shi > 0xfff || r.info.tlo > 0xfff || r.info.thi > 0xfff)
			return false;
		r.info.mode = UploadMode(mode);
		r.info.fmt = TextureFormat(fmt);
		r.info.size = TextureSize(size);
		r.fmt = TextureFormat(w[5] & 15);
		r.size = TextureSize(w[5] >> 4 & 15);
		if (r.info.mode != UploadMode::Block && (r.info.thi >> 2) < (r.info.tlo >> 2))
			return false;
		l = r;
		bound = w[5] >> 17 & 1;
		return true;
	}
};
}
}
