// SPDX-License-Identifier: MIT
//
// Which loads and draws the framebuffer-effect path takes on (ADR-0045,
// rdp_fb_effects.hpp). A miss leaves a draw at native resolution and a false
// hit costs GPU time, and no picture shows the second, so both are pinned here.
#include "rdp_fb_effects.hpp"
#include <cstdio>

using namespace RDP;
using detail::FBEffectTracker;

namespace
{
int failures;

void check(bool ok, const char *what)
{
	if (!ok)
	{
		fprintf(stderr, "FAIL: %s\n", what);
		failures++;
	}
}

constexpr uint32_t PICTURE = 0x100000, WIDTH = 320, BYTES = WIDTH * 240 * 2;

// Six lines of 320 16-bit texels, or `texels` of them, from addr to TMEM offset.
UploadInfo tile_load(uint32_t addr, uint32_t tmem_offset, int texels = 320, int lines = 6)
{
	UploadInfo upload = {};
	upload.width = texels;
	upload.height = lines;
	upload.vram_addr = int32_t(addr);
	upload.vram_width = WIDTH;
	upload.vram_effective_width = texels;
	upload.vram_size = upload.tmem_size = int32_t(TextureSize::Bpp16);
	upload.tmem_stride_words = texels;
	upload.tmem_offset = int32_t(tmem_offset);
	upload.mode = int32_t(UploadMode::Tile);
	return upload;
}

TileInfo tile(uint32_t offset, uint32_t stride, uint32_t lines)
{
	TileInfo info;
	info.meta.offset = offset;
	info.meta.stride = stride;
	info.meta.flags = TILE_INFO_CLAMP_T_BIT;
	info.size.thi = (lines - 1) << 2;
	return info;
}
}

int main()
{
	constexpr auto TEXEL0 = RASTERIZATION_USES_TEXEL0_BIT;
	TileInfo tiles[Limits::MaxNumTiles];
	tiles[0] = tile(0, 640, 6);
	tiles[1] = tile(0xf80, 32, 1);

	FBEffectTracker tracker;
	check(!tracker.reads_target(tile_load(PICTURE, 0)), "nothing is a picture before one is drawn");
	tracker.add_target(PICTURE, BYTES, TextureSize::Bpp16);
	check(tracker.reads_target(tile_load(PICTURE + 6 * 640, 0)), "a strip of the picture");
	check(!tracker.reads_target(tile_load(PICTURE + BYTES, 0)), "the bytes after the picture");
	check(!tracker.reads_target(tile_load(PICTURE - 6 * 640, 0)), "the bytes before the picture");

	check(tracker.load(tile_load(PICTURE, 0), 640, false) == 0 && !tracker.any_live(), "no programs yet: native");
	check(tracker.load(tile_load(PICTURE, 0), 640, true) == int32_t(TextureSize::Bpp16), "the load names the pixel size");
	check(tracker.draw_samples(0, TEXEL0, tiles), "a draw of the strip");
	check(!tracker.draw_samples(1, TEXEL0, tiles), "a draw of another part of TMEM");
	check(tracker.draw_samples(7, RASTERIZATION_USES_TEXEL1_BIT, tiles), "TEXEL1 reads the next tile");
	check(!tracker.draw_samples(0, RASTERIZATION_FILL_BIT, tiles), "a fill samples nothing");
	check(!tracker.draw_samples(0, 0, tiles), "a combiner without texels samples nothing");

	// A palette over part of the strip leaves the rest; a texture over all of it ends the effect.
	UploadInfo palette = tile_load(0, 0x800, 256, 1);
	palette.mode = int32_t(UploadMode::TLUT);
	tracker.load(palette, 0, true);
	check(tracker.draw_samples(0, TEXEL0, tiles), "the lower half after a palette load");
	tracker.load(tile_load(0, 0), 640, true);
	check(!tracker.any_live(), "a texture over the whole strip");

	// A block load that skips words may leave picture texels behind.
	tracker.load(tile_load(PICTURE, 0), 640, true);
	UploadInfo block = tile_load(0, 0, 1024, 1);
	block.mode = int32_t(UploadMode::Block);
	block.tmem_stride_words = 16;
	tracker.load(block, 128, true);
	check(tracker.draw_samples(0, TEXEL0, tiles), "a skipping block load clears nothing");

	// The later of two overlapping pictures says how wide its pixels are.
	tracker.add_target(PICTURE, BYTES * 2, TextureSize::Bpp32);
	check(tracker.load(tile_load(PICTURE, 0), 640, true) == int32_t(TextureSize::Bpp32), "the last picture drawn");
	tracker.add_target(PICTURE, 640, TextureSize::Bpp16);
	check(tracker.load(tile_load(PICTURE + 100 * 640, 0), 640, true) == int32_t(TextureSize::Bpp16),
	      "a short pass does not shrink its picture");

	// Many small pictures drawn after the main one do not push it out.
	constexpr uint32_t SMALL = 0x200000, SMALL_BYTES = 64 * 64 * 2;
	for (uint32_t i = 0; i < 48; i++)
		tracker.add_target(SMALL + i * SMALL_BYTES, SMALL_BYTES, TextureSize::Bpp16);
	check(tracker.reads_target(tile_load(PICTURE + 6 * 640, 0)), "the picture after 48 small ones");

	tracker.forget_tmem();
	check(!tracker.any_live(), "a loaded state has no picture in TMEM");
	return failures != 0;
}
