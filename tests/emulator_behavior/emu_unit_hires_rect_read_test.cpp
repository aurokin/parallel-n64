// SPDX-License-Identifier: MIT
//
// Which texels a texture rectangle reads, and when a pack is asked for a texture
// at that size (rdp_hires_rect_read.hpp).
#include "rdp_hires_rect_read.hpp"
#include "rdp_tex_rect_policy.hpp"
#include <cstdio>

using namespace RDP;
using namespace RDP::detail;

namespace
{
unsigned failures;

struct Case
{
	const char *name;
	// The tile's last texel and mask, and the mode.
	unsigned tile_w, tile_h;
	StaticRasterizationFlags flags;
	// The rectangle's edges in quarter pixels, its first texel in 1/32, its step in 1/1024.
	unsigned x0, y0, x1, y1;
	int s, t, dsdx, dtdy;
	// What is looked up a second time, 0x0 for nothing.
	unsigned want_w, want_h;
	unsigned mask_s = 0, mask_t = 0;
	unsigned shift_t = 0;
	unsigned origin_t = 0;
	bool flip = false;
};

void check(const Case &c)
{
	TextureRectanglePolicyInput in;
	in.rect.xh = c.x0;
	in.rect.yh = c.y0;
	in.rect.xl = c.x1;
	in.rect.yl = c.y1;
	in.rect = apply_copy_fill_y_adjust(in.rect, c.flags);
	in.word2 = (uint32_t(uint16_t(c.s)) << 16) | uint16_t(c.t);
	in.word3 = (uint32_t(uint16_t(c.dsdx)) << 16) | uint16_t(c.dtdy);
	in.raster_flags = c.flags;
	in.flip = c.flip;
	const auto rect = build_texture_rectangle_policy(in);

	TileMeta meta = {};
	meta.fmt = TextureFormat::RGBA;
	meta.size = TextureSize::Bpp16;
	meta.stride = 256;
	meta.mask_s = uint8_t(c.mask_s);
	meta.mask_t = uint8_t(c.mask_t);
	meta.shift_t = uint8_t(c.shift_t);
	TileSize size = {};
	size.shi = (c.tile_w - 1) << 2;
	size.tlo = c.origin_t << 2;
	size.thi = (c.origin_t + c.tile_h - 1) << 2;
	HiresCompatView view, out;
	if (!compute_hires_compat_view(meta, size, 0x1000, {}, view))
	{
		printf("FAIL: %s: no view\n", c.name);
		failures++;
		return;
	}
	const bool found = hires_rect_read_view(hires_rect_read(rect.setup, rect.attr, c.flags), meta, size, view, out);
	const unsigned w = found ? out.width : 0, h = found ? out.height : 0;
	if (w == c.want_w && h == c.want_h && (!found || (out.address == view.address && out.row_stride == view.row_stride)))
		return;
	printf("FAIL: %s: %ux%u, not %ux%u\n", c.name, w, h, c.want_w, c.want_h);
	failures++;
}
}

int main()
{
	const StaticRasterizationFlags linear = RASTERIZATION_SAMPLE_MODE_BIT, point = 0;
	const StaticRasterizationFlags copy = RASTERIZATION_COPY_BIT, aa = RASTERIZATION_AA_BIT | linear;
	const int one = 1024, step4 = 4096;
	const Case cases[] = {
		// name, tile, mode, edges, first texel, step, looked up
		{ "a strip whose tile has a row too many", 64, 7, linear, 0, 0, 256, 24, 0, 0, one, one, 64, 6 },
		{ "the same, point sampled", 64, 7, point, 0, 0, 256, 24, 0, 0, one, one, 64, 6 },
		{ "the same in copy mode, whose edges are inclusive", 64, 7, copy, 0, 0, 252, 20, 0, 0, step4, one, 64, 6 },
		{ "the same elsewhere on the screen", 64, 7, linear, 40, 84, 296, 108, 0, 0, one, one, 64, 6 },
		{ "a column too many", 64, 6, linear, 0, 0, 252, 24, 0, 0, one, one, 63, 6 },
		{ "both too many", 64, 7, linear, 0, 0, 252, 24, 0, 0, one, one, 63, 6 },
		{ "a tile that fits", 64, 6, linear, 0, 0, 256, 24, 0, 0, one, one, 0, 0 },
		{ "two rows too many", 64, 8, linear, 0, 0, 256, 24, 0, 0, one, one, 0, 0 },
		{ "a row too many, but most columns unread", 64, 7, linear, 0, 0, 128, 24, 0, 0, one, one, 0, 0 },
		{ "a rectangle from the second row on", 64, 7, linear, 0, 0, 256, 24, 0, 32, one, one, 0, 0 },
		{ "a tile that does not begin at 0", 64, 7, linear, 0, 0, 256, 24, 0, 320, one, one, 64, 6, 0, 0, 0, 10 },
		{ "a mask that ends the tile", 64, 17, linear, 0, 0, 256, 64, 0, 0, one, one, 0, 0, 0, 4 },
		{ "a strip that repeats sideways", 32, 7, linear, 0, 0, 256, 24, 0, 0, one, one, 32, 6, 5 },
		{ "half a texel down, where the filter reads the row after", 64, 7, linear, 0, 0, 256, 24, 0, 16, one, one, 0, 0 },
		{ "half a texel down, point sampled", 64, 7, point, 0, 0, 256, 24, 0, 16, one, one, 64, 6 },
		{ "twice as large, where the filter reads the row after", 64, 7, linear, 0, 0, 512, 48, 0, 0, 512, 512, 0, 0 },
		{ "twice as large, point sampled", 64, 7, point, 0, 0, 512, 48, 0, 0, 512, 512, 64, 6 },
		{ "upside down", 64, 7, linear, 0, 0, 256, 24, 0, 160, one, -one, 64, 6 },
		{ "a tile shift", 64, 7, linear, 0, 0, 256, 24, 0, 0, one, 2048, 64, 6, 0, 0, 1 },
		{ "a tile shift the other way", 64, 7, linear, 0, 0, 256, 24, 0, 0, one, 512, 64, 6, 0, 0, 15 },
		{ "axes swapped", 7, 64, linear, 0, 0, 256, 24, 0, 0, one, one, 6, 64, 0, 0, 0, 0, true },
		{ "an edge a quarter pixel in, without anti-aliasing", 64, 7, linear, 0, 0, 256, 25, 0, 0, one, one, 0, 0 },
		{ "a top edge in the first pixel, anti-aliased", 64, 7, aa, 0, 2, 256, 24, 0, 0, one, one, 64, 6 },
		{ "a top edge in the first pixel, whose line is not drawn", 64, 7, linear, 0, 2, 256, 24, 0, 0, one, one, 0, 0 },
		{ "an empty rectangle", 64, 7, linear, 0, 24, 256, 24, 0, 0, one, one, 0, 0 },
		{ "a one-row tile", 64, 1, linear, 0, 0, 256, 4, 0, 0, one, one, 0, 0 },
		{ "perspective", 64, 7, linear | RASTERIZATION_PERSPECTIVE_CORRECT_BIT, 0, 0, 256, 24, 0, 0, one, one, 0, 0 },
		{ "the next pixel's texel as the second", 65, 6, linear | RASTERIZATION_USES_PIPELINED_TEXEL1_BIT,
		  0, 0, 256, 24, 0, 0, one, one, 0, 0 },
	};
	for (const Case &c : cases)
		check(c);

	// A remembered lookup holds for the same texels, format, tile and rectangle only.
	HiresCompatView tile, read;
	tile.address = 0x1000;
	tile.row_stride = 128;
	tile.width = 64;
	tile.height = 7;
	read = tile;
	read.height = 6;
	HiresRectReadMemo memo;
	const auto expect = [](bool ok, const char *what) {
		if (!ok)
		{
			printf("FAIL: memo: %s\n", what);
			failures++;
		}
	};
	expect(!memo.matches(0, 0, {}, {}), "nothing is known at first");
	memo.store(5, 2, tile, read, false);
	expect(memo.matches(5, 2, tile, read) && !memo.found(), "the same lookup is known");
	expect(!memo.matches(6, 2, tile, read), "other texels are not");
	expect(!memo.matches(5, 3, tile, read), "another format is not");
	HiresCompatView other = tile;
	other.address += 8;
	expect(!memo.matches(5, 2, other, read), "another place is not");
	other = read;
	other.width = 63;
	expect(!memo.matches(5, 2, tile, other), "another part of the tile is not");
	memo.store(5, 2, tile, read, true);
	expect(memo.matches(5, 2, tile, read) && memo.found(), "a hit is known as one");

	if (failures)
		return 1;
	printf("hires rect read: %zu rectangles and the memo\n", sizeof(cases) / sizeof(cases[0]));
	return 0;
}
