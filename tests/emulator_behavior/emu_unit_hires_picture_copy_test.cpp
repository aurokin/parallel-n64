// SPDX-License-Identifier: MIT
//
// HiresPictureCopy: which strip copies make up a picture, and the checksum it
// is looked up by. The two shapes are the games' own: Ocarina of Time copies
// 320x6 LoadTile strips with rows 664 bytes apart in TMEM, Resident Evil 2 copies LoadBlock strips through a
// view 512 wide and then draws to the same image 328 wide.
#include "rdp_hires_picture_copy.hpp"
#include "rdp_tex_rect_policy.hpp"
#include <cstdio>
#include <vector>

using namespace RDP;
using detail::HiresPictureCopy;

namespace
{
unsigned failures;

void expect(bool condition, const char *what)
{
	if (!condition)
	{
		fprintf(stderr, "FAIL: %s\n", what);
		failures++;
	}
}

constexpr uint32_t SOURCE = 0x21bee0, IMAGE = 0x3b5000;

struct Shape
{
	UploadMode mode;
	uint32_t copy_width, strip_rows, dxt, tmem_stride;
};
constexpr Shape TILES = { UploadMode::Tile, 320, 6, 0, 664 };
constexpr Shape BLOCKS = { UploadMode::Block, 512, 4, 16, 1024 };

struct Rig
{
	std::vector<uint8_t> rdram = std::vector<uint8_t>(8 << 20);
	HiresPictureCopy copy;
	uint32_t undrawn = 0; // an address RDRAM does not hold the last draw of yet
	std::vector<HiresPictureCopy::Picture> pictures;

	Rig()
	{
		for (size_t i = 0; i < rdram.size(); i++)
			rdram[i] = uint8_t((i * 2654435761u) >> 13);
		copy.enable(true);
	}

	void take()
	{
		copy.take([this](const HiresPictureCopy::Picture &picture) {
			pictures.push_back(picture);
			return false;
		});
	}

	// What the renderer does for one strip.
	void strip(const Shape &shape, uint32_t source, uint32_t image, uint32_t row, uint32_t rows, uint32_t s = 0)
	{
		load(shape, source, rows);
		rectangle(shape, image, row, rows, s);
	}

	void load(const Shape &shape, uint32_t source, uint32_t rows)
	{
		const uint32_t width = shape.copy_width;
		LoadTileInfo info = {};
		info.tex_addr = source;
		info.tex_width = width;
		info.size = TextureSize::Bpp16;
		info.mode = shape.mode;
		info.shi = uint16_t(shape.mode == UploadMode::Block ? width * rows - 1 : (width - 1) << 2);
		info.thi = uint16_t(shape.mode == UploadMode::Block ? shape.dxt : (rows - 1) << 2);
		TileMeta meta = tile(shape.tmem_stride).meta;
		if (shape.mode == UploadMode::Block)
			meta.stride = 0;
		copy.load(rdram.data(), rdram.size(), info, meta, true, [this](uint32_t addr, uint32_t bytes) {
			return undrawn < addr || undrawn >= addr + bytes;
		});
	}

	void rectangle(const Shape &shape, uint32_t image, uint32_t row, uint32_t rows, uint32_t s = 0)
	{
		const uint32_t width = shape.copy_width;
		detail::TextureRectanglePolicyInput in;
		in.rect.xl = (width - 1) << 2;
		in.rect.yh = row << 2;
		in.rect.yl = ((row + rows - 1) << 2) | 3;
		in.word2 = s << 16;
		in.word3 = (4u << 26) | (1u << 10);
		in.raster_flags = RASTERIZATION_COPY_BIT;
		const auto rect = detail::build_texture_rectangle_policy(in);
		const ScissorState scissor = { 0, 0, width << 2, 480 << 2 };
		const auto next = copy.strip(rect.setup, rect.attr, tile(shape.tmem_stride), RASTERIZATION_COPY_BIT, scissor, image, width,
		                             FBFormat::RGBA5551);
		if (!copy.extends(next))
			take();
		copy.add(next, image, width, {});
	}

	void picture(const Shape &shape, uint32_t source, uint32_t image, uint32_t rows)
	{
		for (uint32_t row = 0; row < rows; row += shape.strip_rows)
			strip(shape, source + row * shape.copy_width * 2, image, row, std::min(shape.strip_rows, rows - row));
	}

	uint32_t checksum(uint32_t source, uint32_t width, uint32_t height) const
	{
		return rice_crc32_wrapped(rdram.data(), rdram.size(), source, width, height, 2, width * 2);
	}

	static TileInfo tile(uint32_t stride)
	{
		TileInfo info;
		info.meta.stride = stride;
		return info;
	}
};

// A strip whose texels are not in RDRAM yet is no part of a picture.
void check_undrawn_source()
{
	Rig rig;
	rig.undrawn = SOURCE + 100 * 640;
	rig.picture(TILES, SOURCE, IMAGE, 240);
	rig.take();
	for (const auto &picture : rig.pictures)
		expect(picture.checksum != rig.checksum(SOURCE, 320, 240), "undrawn source: not the whole picture");
	rig.pictures.clear();
	rig.undrawn = 0;
	rig.picture(TILES, SOURCE, IMAGE, 240);
	rig.take();
	expect(rig.pictures.size() == 1 && rig.pictures[0].checksum == rig.checksum(SOURCE, 320, 240),
	       "undrawn source: whole again once it has landed");
}

void check_whole_pictures()
{
	Rig rig;
	rig.copy.view(IMAGE, 320);
	rig.picture(TILES, SOURCE, IMAGE, 240);
	expect(rig.pictures.empty() && rig.copy.pending(), "tiles: the copy is one picture");
	rig.take();
	expect(rig.pictures.size() == 1 && rig.pictures[0].width == 320 && rig.pictures[0].height == 240 &&
	           rig.pictures[0].first_row == 0 && rig.pictures[0].image_addr == IMAGE &&
	           rig.pictures[0].checksum == rig.checksum(SOURCE, 320, 240),
	       "tiles: 320x240, keyed over the source");

	Rig close;
	close.picture({ UploadMode::Tile, 320, 6, 0, 640 }, SOURCE, IMAGE, 240);
	close.take();
	expect(close.pictures.size() == 1 && close.pictures[0].checksum == close.checksum(SOURCE, 320, 240),
	       "tiles: rows without a gap in TMEM are the same picture");

	Rig skewed;
	for (uint32_t row = 0; row < 240; row += 6)
	{
		skewed.load(TILES, SOURCE + row * 640, 6);
		skewed.rectangle({ UploadMode::Tile, 320, 6, 0, 640 }, IMAGE, row, 6);
	}
	skewed.take();
	expect(skewed.pictures.empty(), "tiles: drawn with another stride than loaded, the texels are others");

	// 138 rows of 512 are 215 rows of 328 and a part of one.
	rig.pictures.clear();
	rig.copy.view(IMAGE, 512);
	rig.picture(BLOCKS, SOURCE, IMAGE, 138);
	rig.copy.view(IMAGE, 328);
	rig.take();
	expect(!rig.pictures.empty() && rig.pictures[0].width == 328 && rig.pictures[0].height == 215 &&
	           rig.pictures[0].checksum == rig.checksum(SOURCE, 328, 215),
	       "blocks: as wide as the image drawn to next");

	// A second frame may show the copy before that image is set.
	rig.pictures.clear();
	rig.copy.view(IMAGE, 512);
	rig.picture(BLOCKS, SOURCE, IMAGE, 138);
	rig.take();
	expect(!rig.pictures.empty() && rig.pictures[0].width == 328, "blocks: the image's width is remembered");
}

void check_partial_and_scrolled()
{
	Rig rig;
	rig.copy.view(IMAGE, 320);
	const uint32_t whole = rig.checksum(SOURCE, 320, 240);
	const auto none_whole = [&] {
		for (const auto &picture : rig.pictures)
			if (picture.checksum == whole)
				return false;
		return true;
	};
	rig.picture(TILES, SOURCE, IMAGE, 234);
	rig.take();
	expect(rig.pictures.size() == 1 && none_whole(), "a copy that stops early is not the picture");

	rig.pictures.clear();
	rig.picture(TILES, SOURCE + 640, IMAGE, 240);
	rig.take();
	expect(none_whole(), "a copy scrolled by one row is not the picture");

	rig.pictures.clear();
	for (uint32_t row = 0; row < 240; row += 6)
		rig.strip(TILES, SOURCE + row * 640, IMAGE, row, 6, 1 << 5);
	rig.take();
	expect(rig.pictures.empty(), "strips scrolled sideways are no picture");

	for (uint32_t row = 0; row < 240; row += 6)
		if (row != 120)
			rig.strip(TILES, SOURCE + row * 640, IMAGE, row, 6);
	rig.take();
	expect(none_whole(), "a copy with a strip left out is not the picture");
}

void check_source_writes()
{
	Rig rig;
	rig.copy.view(IMAGE, 320);
	const uint32_t whole = rig.checksum(SOURCE, 320, 240);

	rig.picture(TILES, SOURCE, IMAGE, 240);
	rig.rdram[SOURCE + 5000] ^= 0x40;
	rig.take();
	expect(rig.pictures.back().checksum == whole, "a write after the strips does not change the picture");

	rig.picture(TILES, SOURCE, IMAGE, 240);
	rig.take();
	expect(rig.pictures.back().checksum == rig.checksum(SOURCE, 320, 240) && rig.pictures.back().checksum != whole,
	       "a source drawn into is another picture");

	rig.rdram[SOURCE + 5000] ^= 0x40;
	rig.load(TILES, SOURCE, 6);
	rig.rdram[SOURCE + 100] ^= 0x40;
	rig.rectangle(TILES, IMAGE, 0, 6);
	rig.rdram[SOURCE + 100] ^= 0x40;
	for (uint32_t row = 6; row < 240; row += 6)
		rig.strip(TILES, SOURCE + row * 640, IMAGE, row, 6);
	rig.take();
	expect(rig.pictures.back().checksum == whole, "a write between load and rectangle does not change the picture");
}

void check_checksum_reuse()
{
	Rig rig;
	rig.copy.view(IMAGE, 320);
	rig.copy.view(IMAGE + 0x25800, 320);
	for (unsigned frame = 0; frame < 4; frame++)
	{
		// Two pictures a frame, to alternating images.
		const uint32_t image = IMAGE + (frame & 1) * 0x25800;
		rig.picture(TILES, SOURCE, image, 240);
		rig.picture(TILES, SOURCE + 0x40000, image, 240);
		rig.take();
	}
	expect(rig.pictures.size() == 8, "a second copy in one frame is its own picture");
	expect(rig.copy.checksums() == 2, "an unchanged source is hashed once");
	expect(rig.pictures[6].checksum == rig.checksum(SOURCE, 320, 240) &&
	           rig.pictures[7].checksum == rig.checksum(SOURCE + 0x40000, 320, 240),
	       "each picture keeps its own checksum");

	// The same start, but shorter and then whole again.
	rig.picture(TILES, SOURCE, IMAGE, 120);
	rig.take();
	expect(rig.pictures.back().checksum == rig.checksum(SOURCE, 320, 120), "a shorter copy is hashed over its own rows");
	rig.rdram[SOURCE + 200 * 640] ^= 1;
	rig.picture(TILES, SOURCE, IMAGE, 240);
	rig.take();
	expect(rig.pictures.back().checksum == rig.checksum(SOURCE, 320, 240),
	       "rows the shorter copy left out are compared again");
}

void check_forget()
{
	Rig rig;
	rig.copy.view(IMAGE, 320);
	rig.picture(TILES, SOURCE, IMAGE, 120);
	rig.copy.forget();
	for (uint32_t row = 120; row < 240; row += 6)
		rig.strip(TILES, SOURCE + row * 640, IMAGE, row, 6);
	rig.take();
	expect(rig.pictures.size() == 1 && rig.pictures[0].first_row == 120 && rig.pictures[0].height == 120,
	       "strips from before a savestate do not count");

	rig.pictures.clear();
	rig.copy.enable(false);
	rig.picture(TILES, SOURCE, IMAGE, 240);
	rig.take();
	expect(rig.pictures.empty(), "nothing is followed while the pack has no pictures");
}
}

int main()
{
	check_whole_pictures();
	check_undrawn_source();
	check_partial_and_scrolled();
	check_source_writes();
	check_checksum_reuse();
	check_forget();
	if (failures)
		return 1;
	printf("emu_unit_hires_picture_copy_test: PASS\n");
	return 0;
}
