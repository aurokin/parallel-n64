// SPDX-License-Identifier: MIT
//
// Which texture loads read a picture the renderer holds upscaled, and which
// draws sample one (ADR-0045).
//
// A game builds many effects from its own picture: it loads strips of the
// colour or depth buffer into TMEM and draws them again. TMEM holds native
// texels, so above 1x such a draw is a low-resolution patch. For these draws
// the renderer keeps a second TMEM with every upscaled sample of each texel
// (tmem_update.comp, FB_EFFECT). This file decides, from the commands alone,
// when that work is needed.
//
// It never decides whether an upscaled sample may be used. The GPU does that
// per texel, by comparing RDRAM with the copy the upscaled samples belong to,
// so a word the CPU wrote is always the native word. Being wrong here can only
// cost time (a load marked without need) or keep the native texel (a load or
// draw missed).

#pragma once

#include "rdp_common.hpp"
#include "rdp_data_structures.hpp"
#include <algorithm>
#include <array>
#include <bitset>
#include <stdint.h>

namespace RDP::detail
{
// StaticRasterizationState::texture_fmt of a draw that samples such texels.
// The flags have no spare bit, and a format needs three. The bit separates
// these draws into batches of their own and selects their program; shaders
// never receive it.
constexpr uint32_t FB_EFFECT_STATE_BIT = 1u << 31;

// UploadInfo::fb_effect, read by tmem_update.comp's FB_EFFECT variant: the
// TextureSize of the source picture's pixels (0: not a picture), and whether a
// draw samples TMEM as this load leaves it.
constexpr int32_t FB_EFFECT_UPLOAD_SIZE_MASK = 0xff;
constexpr int32_t FB_EFFECT_UPLOAD_SAMPLED_BIT = 1 << 8;

class FBEffectTracker
{
public:
	// The upscaled pass drew into [addr, addr + bytes) with this pixel size.
	void add_target(uint32_t addr, uint32_t bytes, TextureSize pixel_size)
	{
		if (bytes == 0)
			return;
		auto same = std::find_if(targets.begin(), targets.end(), [&](const Target &t) {
			return t.end != t.begin && t.begin == addr && t.pixel_size == pixel_size;
		});
		Target target = { addr, addr + bytes, pixel_size };
		if (same == targets.end())
			same = targets.end() - 1;
		else
			target.end = std::max(target.end, same->end);
		// Most recent first: where two overlap, the later one says what the pixels are.
		std::move_backward(targets.begin(), same, same + 1);
		targets.front() = target;
	}

	// Follow one load. Returns the pixel size of the picture it reads, or 0.
	// allow_live is false while the renderer has no program for these draws.
	int32_t load(const UploadInfo &upload, uint32_t tile_stride, bool allow_live)
	{
		const uint32_t offset = uint32_t(upload.tmem_offset) >> 3;
		if (UploadMode(upload.mode) == UploadMode::TLUT)
		{
			// Every palette entry fills one TMEM word.
			if (TextureSize(upload.vram_size) == TextureSize::Bpp16)
				mark(offset, uint32_t(upload.vram_effective_width), 512, false);
			return 0;
		}

		const bool yuv = TextureFormat(upload.tmem_fmt) == TextureFormat::YUV;
		const int32_t source = allow_live && !yuv ? source_pixel_size(upload) : 0;
		const bool live = source != 0;

		// Clearing words the load does not write would lose a picture, so a
		// load whose words are not simply consecutive lines clears nothing.
		const bool split = yuv || TextureSize(upload.tmem_size) == TextureSize::Bpp32;
		const bool block_skips = UploadMode(upload.mode) == UploadMode::Block && upload.tmem_stride_words != 0;
		const bool plain = upload.tmem_size == upload.vram_size && !block_skips;
		if (!plain)
		{
			if (live)
				words.set();
			return source;
		}

		const uint32_t line_words = (uint32_t(upload.width) + 3) >> 2;
		for (int32_t y = 0; y < upload.height; y++)
			mark(offset + uint32_t(y) * (tile_stride >> 3), line_words, split ? 256 : 512, live);
		return source;
	}

	// Whether a load reads a picture's texels.
	bool reads_target(const UploadInfo &upload) const
	{
		return UploadMode(upload.mode) != UploadMode::TLUT &&
		       TextureFormat(upload.tmem_fmt) != TextureFormat::YUV && source_pixel_size(upload) != 0;
	}

	bool any_live() const { return words.any(); }

	// Whether a draw can sample a picture's texels. A superset: the level a
	// pixel samples and the coordinates it reaches are not known here.
	bool draw_samples(unsigned tile, StaticRasterizationFlags flags, const TileInfo (&tiles)[Limits::MaxNumTiles]) const
	{
		if (words.none() || (flags & RASTERIZATION_FILL_BIT))
			return false;
		if (flags & RASTERIZATION_COPY_BIT)
			return tile_live(tiles[tile & 7]);
		if (!(flags & (RASTERIZATION_USES_TEXEL0_BIT | RASTERIZATION_USES_TEXEL1_BIT |
		               RASTERIZATION_USES_PIPELINED_TEXEL1_BIT)))
			return false;
		unsigned last = (flags & RASTERIZATION_USES_TEXEL1_BIT) ? 1 : 0;
		if (flags & RASTERIZATION_TEX_LOD_ENABLE_BIT)
			last = std::max(last, ((tile >> 3) & 7) + ((flags & RASTERIZATION_DETAIL_LOD_ENABLE_BIT) ? 1u : 0u));
		for (unsigned level = 0; level <= last; level++)
			if (tile_live(tiles[(tile + level) & 7]))
				return true;
		return false;
	}

	// TMEM was replaced from outside: power-on or a loaded state.
	void forget_tmem() { words.reset(); }

private:
	struct Target
	{
		uint32_t begin, end; // equal: unused
		TextureSize pixel_size;
	};
	// Double and triple buffers in colour and depth, pictures the game sets
	// aside, and every small off-screen pass of a frame or two: these must not
	// push the main picture out, or an effect would change between sharp and
	// native from frame to frame.
	std::array<Target, 64> targets{};
	// TMEM words (8 bytes) that may hold a picture's texels.
	std::bitset<512> words;

	void mark(uint32_t first, uint32_t count, uint32_t wrap, bool live)
	{
		count = std::min(count, wrap);
		for (uint32_t i = 0; i < count; i++)
		{
			const uint32_t word = (first + i) & (wrap - 1);
			words[word] = live;
			if (wrap == 256)
				words[word + 256] = live;
		}
	}

	int32_t source_pixel_size(const UploadInfo &upload) const
	{
		const unsigned shift = unsigned(upload.vram_size) - 1;
		const uint32_t begin = uint32_t(upload.vram_addr);
		const uint32_t pixels = uint32_t(upload.height - 1) * uint32_t(upload.vram_width) +
		                        uint32_t(upload.vram_effective_width);
		const uint32_t end = begin + (pixels << shift);
		for (auto &target : targets)
			if (target.end != target.begin && begin < target.end && end > target.begin)
				return int32_t(target.pixel_size);
		return 0;
	}

	bool tile_live(const TileInfo &tile) const
	{
		uint32_t rows = (((tile.size.thi >> 2) - (tile.size.tlo >> 2)) & 0x3ff) + 1;
		if (tile.meta.mask_t)
		{
			const uint32_t period = 1u << std::min<unsigned>(tile.meta.mask_t, 10);
			rows = (tile.meta.flags & TILE_INFO_CLAMP_T_BIT) ? std::min(rows, period) : period;
		}
		const bool split = tile.meta.size == TextureSize::Bpp32 || tile.meta.fmt == TextureFormat::YUV;
		const uint32_t count = std::min(std::max(tile.meta.stride >> 3, 1u) * rows, 512u);
		const uint32_t first = tile.meta.offset >> 3;
		for (uint32_t i = 0; i < count; i++)
			if (words[(first + i) & 511] || (split && words[(first + i + 256) & 511]))
				return true;
		return false;
	}
};
}
