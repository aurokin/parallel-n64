// SPDX-License-Identifier: MIT
// Packs that are folders of picture files: the picture decoders, and which
// file becomes which texture. Packs come from anywhere, so damaged files are
// part of the job.
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_folder.hpp"
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_image_file.hpp"
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_replacement.hpp"
#include "support/hires_jpeg_samples.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <unistd.h>
#include <vector>
#include <zlib.h>

using namespace RDP;
namespace fs = std::filesystem;

namespace
{
void check(bool condition, const std::string &message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

using Bytes = std::vector<uint8_t>;

void append_be32(Bytes &out, uint32_t value)
{
	for (int shift = 24; shift >= 0; shift -= 8)
		out.push_back(uint8_t(value >> shift));
}

void append_chunk(Bytes &out, const char *type, const Bytes &body)
{
	append_be32(out, uint32_t(body.size()));
	const size_t start = out.size();
	out.insert(out.end(), type, type + 4);
	out.insert(out.end(), body.begin(), body.end());
	append_be32(out, uint32_t(crc32(0, out.data() + start, uInt(out.size() - start))));
}

Bytes deflated(const Bytes &bytes)
{
	uLongf size = compressBound(uLong(bytes.size()));
	Bytes out(size);
	check(compress(out.data(), &size, bytes.data(), uLong(bytes.size())) == Z_OK, "compress");
	out.resize(size);
	return out;
}

struct Form { unsigned colour, depth, channels; bool interlaced; };

// Any value of the form's depth, different between neighbours and channels.
unsigned sample(const Form &form, unsigned x, unsigned y, unsigned c)
{
	return ((x * 2654435761u) ^ (y * 40503u * 977u) ^ (c * 7919u * 131u) ^ ((x * y) << 7)) >> 5 & ((1u << form.depth) - 1);
}

// The five filters as the PNG specification defines them, in turn by row.
Bytes encode_png(const Form &form, unsigned width, unsigned height, const Bytes &palette = {}, const Bytes &transparency = {})
{
	static const unsigned adam7[7][4] = { { 0, 0, 8, 8 }, { 4, 0, 8, 8 }, { 0, 4, 4, 8 }, { 2, 0, 4, 4 },
	                                      { 0, 2, 2, 4 }, { 1, 0, 2, 2 }, { 0, 1, 1, 2 } };
	Bytes raw;
	const size_t bpp = std::max(1u, form.depth * form.channels / 8);
	for (unsigned pass = 0; pass < (form.interlaced ? 7u : 1u); pass++)
	{
		const unsigned x0 = form.interlaced ? adam7[pass][0] : 0, y0 = form.interlaced ? adam7[pass][1] : 0;
		const unsigned dx = form.interlaced ? adam7[pass][2] : 1, dy = form.interlaced ? adam7[pass][3] : 1;
		if (x0 >= width || y0 >= height)
			continue;
		Bytes above;
		unsigned filter = 0;
		for (unsigned y = y0; y < height; y += dy)
		{
			Bytes row;
			unsigned bits = 0, held = 0;
			for (unsigned x = x0; x < width; x += dx)
				for (unsigned c = 0; c < form.channels; c++)
				{
					held = held << form.depth | sample(form, x, y, c);
					for (bits += form.depth; bits >= 8; bits -= 8)
						row.push_back(uint8_t(held >> (bits - 8)));
				}
			if (bits)
				row.push_back(uint8_t(held << (8 - bits)));
			if (above.empty())
				above.assign(row.size(), 0);
			raw.push_back(uint8_t(filter));
			for (size_t i = 0; i < row.size(); i++)
			{
				const int a = i >= bpp ? row[i - bpp] : 0, b = above[i], d = i >= bpp ? above[i - bpp] : 0;
				const int p = a + b - d, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - d);
				const int predicted[5] = { 0, a, b, (a + b) / 2, pa <= pb && pa <= pc ? a : pb <= pc ? b : d };
				raw.push_back(uint8_t(row[i] - predicted[filter]));
			}
			filter = (filter + 1) % 5;
			above = row;
		}
	}
	Bytes out = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 }, header;
	append_be32(header, width);
	append_be32(header, height);
	for (unsigned value : { form.depth, form.colour, 0u, 0u, form.interlaced ? 1u : 0u })
		header.push_back(uint8_t(value));
	append_chunk(out, "IHDR", header);
	append_chunk(out, "tEXt", { 'a', 0, 'b' });
	if (!palette.empty())
		append_chunk(out, "PLTE", palette);
	if (!transparency.empty())
		append_chunk(out, "tRNS", transparency);
	// Encoders split the stream wherever they like.
	const auto stream = deflated(raw);
	const size_t cut = stream.size() / 3;
	append_chunk(out, "IDAT", Bytes(stream.begin(), stream.begin() + std::ptrdiff_t(cut)));
	append_chunk(out, "IDAT", {});
	append_chunk(out, "IDAT", Bytes(stream.begin() + std::ptrdiff_t(cut), stream.end()));
	append_chunk(out, "IEND", {});
	return out;
}

const std::vector<Form> all_forms()
{
	std::vector<Form> forms;
	for (bool interlaced : { false, true })
	{
		for (unsigned depth : { 1, 2, 4, 8, 16 })
			forms.push_back({ 0, depth, 1, interlaced });
		for (unsigned depth : { 1, 2, 4, 8 })
			forms.push_back({ 3, depth, 1, interlaced });
		for (unsigned depth : { 8, 16 })
		{
			forms.push_back({ 2, depth, 3, interlaced });
			forms.push_back({ 4, depth, 2, interlaced });
			forms.push_back({ 6, depth, 4, interlaced });
		}
	}
	return forms;
}

void test_png_forms()
{
	Bytes palette, palette_alpha;
	for (unsigned i = 0; i < 256; i++)
	{
		palette.insert(palette.end(), { uint8_t(i), uint8_t(255 - i), uint8_t(i * 7) });
		if (i < 100)
			palette_alpha.push_back(uint8_t(i * 2));
	}
	for (const auto &form : all_forms())
		for (unsigned width : { 1u, 5u, 13u })
			for (unsigned height : { 1u, 11u })
			{
				const auto what = "colour type " + std::to_string(form.colour) + ", " + std::to_string(form.depth) + " bits, " +
				                  std::to_string(width) + "x" + std::to_string(height) + (form.interlaced ? ", interlaced" : "");
				const bool indexed = form.colour == 3;
				// One texel's own value as the transparent one.
				Bytes key;
				if (form.colour == 0 || form.colour == 2)
					for (unsigned c = 0; c < form.channels; c++)
					{
						key.push_back(uint8_t(sample(form, 0, 0, c) >> 8));
						key.push_back(uint8_t(sample(form, 0, 0, c)));
					}
				const Bytes used(palette.begin(), palette.begin() + std::min<std::ptrdiff_t>(768, 3 << form.depth));
				const auto file = encode_png(form, width, height, indexed ? used : Bytes(), indexed ? palette_alpha : key);
				detail::ImageFileInfo info;
				Bytes rgba;
				check(detail::decode_image_file(file, info, rgba) && info.width == width && info.height == height &&
				      !info.indexed && rgba.size() == size_t(width) * height * 4, what + " decodes");
				for (unsigned y = 0; y < height; y++)
					for (unsigned x = 0; x < width; x++)
					{
						const auto value = [&](unsigned c) {
							const unsigned v = sample(form, x, y, c);
							return uint8_t(form.depth == 16 ? v >> 8 : v * 255 / ((1u << form.depth) - 1));
						};
						bool is_key = !key.empty();
						for (unsigned c = 0; c < form.channels; c++)
							is_key = is_key && sample(form, x, y, c) == sample(form, 0, 0, c);
						Bytes expected;
						const unsigned index = sample(form, x, y, 0);
						switch (form.colour)
						{
						case 0: expected = { value(0), value(0), value(0), uint8_t(is_key ? 0 : 255) }; break;
						case 2: expected = { value(0), value(1), value(2), uint8_t(is_key ? 0 : 255) }; break;
						case 3: expected = { palette[3 * index], palette[3 * index + 1], palette[3 * index + 2],
							                 uint8_t(index < 100 ? index * 2 : 255) }; break;
						case 4: expected = { value(0), value(0), value(0), value(1) }; break;
						default: expected = { value(0), value(1), value(2), value(3) }; break;
						}
						check(memcmp(&rgba[(size_t(y) * width + x) * 4], expected.data(), 4) == 0, what + ": texel values");
					}
			}
}

void test_damaged_pictures()
{
	detail::ImageFileInfo info;
	Bytes out;
	for (const Form form : { Form{ 6, 8, 4, false }, Form{ 2, 16, 3, true } })
	{
		const auto good = encode_png(form, 9, 7);
		// Without its last chunk a picture is still whole.
		for (size_t size = 0; size + 12 < good.size(); size++)
			check(!detail::decode_image_file(Bytes(good.begin(), good.begin() + std::ptrdiff_t(size)), info, out),
			      "a PNG cut off at " + std::to_string(size) + " bytes is refused");
		for (size_t at = 0; at < good.size(); at++)
			for (const uint8_t change : { 0x01, 0x80, 0xff })
			{
				auto bad = good;
				bad[at] ^= change;
				if (detail::decode_image_file(bad, info, out))
					check(out.size() == size_t(info.width) * info.height * 4, "a decoded picture has its size");
			}
	}
	// 8192 x 8192 texels in a file of some hundred bytes.
	auto huge = encode_png({ 6, 8, 4, false }, 9, 7);
	huge[18] = huge[22] = 0x20;
	check(!detail::decode_image_file(huge, info, out), "a PNG that promises more than it can hold is refused");
}

Bytes make_bmp(unsigned width, int height, unsigned bits, const Bytes &rows)
{
	Bytes out = { 'B', 'M' };
	const auto le = [&](uint32_t value, unsigned bytes) {
		for (unsigned i = 0; i < bytes; i++)
			out.push_back(uint8_t(value >> (8 * i)));
	};
	le(uint32_t(54 + rows.size()), 4);
	le(0, 4);
	le(54, 4);
	le(40, 4);
	le(width, 4);
	le(uint32_t(height), 4);
	le(1, 2);
	le(bits, 2);
	for (int i = 0; i < 6; i++)
		le(0, 4);
	out.insert(out.end(), rows.begin(), rows.end());
	return out;
}

// How far the decoded texels are from the picture that the samples were made of.
int jpeg_error(const Bytes &file, bool grey)
{
	detail::ImageFileInfo info;
	Bytes rgba;
	check(detail::decode_image_file(file, info, rgba) && info.format == detail::ImageFileFormat::Jpeg && !info.indexed &&
	      info.width == 21 && info.height == 18 && rgba.size() == 21 * 18 * 4, "a JPEG decodes");
	int error = 0;
	for (int y = 0; y < 18; y++)
		for (int x = 0; x < 21; x++)
		{
			const uint8_t *texel = &rgba[size_t(y * 21 + x) * 4];
			const int red = 40 + 8 * x;
			const int expected[4] = { red, grey ? red : 30 + 9 * y, grey ? red : 200 - 5 * x - 3 * y, 255 };
			for (int c = 0; c < 4; c++)
				error = std::max(error, std::abs(texel[c] - expected[c]));
		}
	return error;
}

void test_jpeg()
{
	// What libjpeg's own output is off by, and one more; halved colour is worst at the edges.
	check(jpeg_error(JPEG_FULL_COLOUR, false) <= 4, "a JPEG with full colour and restart markers");
	check(jpeg_error(JPEG_HALF_WIDTH_COLOUR, false) <= 5, "colour at half the width");
	check(jpeg_error(JPEG_HALF_COLOUR, false) <= 9, "colour at half the size");
	check(jpeg_error(JPEG_PROGRESSIVE, false) <= 9, "a progressive JPEG");
	check(jpeg_error(JPEG_GREY, true) <= 1 && jpeg_error(JPEG_GREY_PROGRESSIVE, true) <= 1, "grey JPEGs");

	detail::ImageFileInfo info;
	Bytes out;
	for (const auto *good : { &JPEG_FULL_COLOUR, &JPEG_HALF_COLOUR, &JPEG_PROGRESSIVE, &JPEG_GREY_PROGRESSIVE })
	{
		for (size_t size = 0; size < good->size(); size++)
			check(!detail::decode_image_file(Bytes(good->begin(), good->begin() + std::ptrdiff_t(size)), info, out),
			      "a JPEG cut off at " + std::to_string(size) + " bytes is refused");
		for (size_t at = 0; at < good->size(); at++)
			for (unsigned change = 1; change < 256; change += 6)
			{
				auto bad = *good;
				bad[at] ^= uint8_t(change);
				if (detail::decode_image_file(bad, info, out))
					check(out.size() == size_t(info.width) * info.height * 4, "a decoded picture has its size");
			}
		// 16384 x 4096 texels in a file of some hundred bytes.
		auto huge = *good;
		for (size_t at = 2; at + 9 < huge.size(); at += 2 + size_t(huge[at + 2] << 8 | huge[at + 3]))
			if (huge[at + 1] >= 0xc0 && huge[at + 1] <= 0xc2)
			{
				huge[at + 5] = 0x10;
				huge[at + 7] = 0x40;
				huge[at + 6] = huge[at + 8] = 0;
				break;
			}
		check(detail::read_image_file_info(huge.data(), huge.size(), info) && info.width == 16384 &&
		      !detail::decode_image_file(huge, info, out), "a JPEG that promises more than it can hold is refused");
	}
}

Bytes make_dds(uint32_t width, uint32_t height, uint32_t format_flags, const std::string &code, const std::array<uint32_t, 4> &masks,
               uint32_t pitch, const Bytes &data)
{
	Bytes out = { 'D', 'D', 'S', ' ' };
	const auto le = [&](uint32_t value) {
		for (unsigned i = 0; i < 4; i++)
			out.push_back(uint8_t(value >> (8 * i)));
	};
	for (uint32_t value : { 124u, 0x1007u | (pitch ? 8u : 0u), height, width, pitch })
		le(value);
	while (out.size() < 76)
		out.push_back(0);
	le(32);
	le(format_flags);
	out.insert(out.end(), code.begin(), code.end());
	le(code == std::string(4, 0) ? 32 : 0);
	for (uint32_t mask : masks)
		le(mask);
	out.resize(128);
	out.insert(out.end(), data.begin(), data.end());
	return out;
}

void test_dds()
{
	const auto decode = [](const Bytes &file, uint32_t width, uint32_t height) {
		detail::ImageFileInfo info;
		Bytes out;
		check(detail::decode_image_file(file, info, out) && info.format == detail::ImageFileFormat::Dds && info.width == width &&
		      info.height == height && out.size() == size_t(width) * height * 4, "a DDS decodes");
		for (size_t size = 0; size < file.size(); size++)
			check(!detail::decode_image_file(Bytes(file.begin(), file.begin() + std::ptrdiff_t(size)), info, out), "a DDS cut off is refused");
		detail::decode_image_file(file, info, out);
		return out;
	};
	const auto first_row = [](const Bytes &rgba, unsigned texels) { return Bytes(rgba.begin(), rgba.begin() + texels * 4); };
	// Red and blue; the first row takes colours 0 to 3, the others colour 0.
	const Bytes red_blue = { 0x00, 0xf8, 0x1f, 0x00, 0xe4, 0, 0, 0 }, blue_red = { 0x1f, 0x00, 0x00, 0xf8, 0xe4, 0, 0, 0 };
	const std::string none(4, 0);
	const Bytes four = { 255, 0, 0, 255, 0, 0, 255, 255, 170, 0, 85, 255, 85, 0, 170, 255 };
	check(first_row(decode(make_dds(4, 4, 4, "DXT1", {}, 0, red_blue), 4, 4), 4) == four, "DXT1 with four colours");
	check(first_row(decode(make_dds(4, 4, 4, "DXT1", {}, 0, blue_red), 4, 4), 4) ==
	      Bytes{ 0, 0, 255, 255, 255, 0, 0, 255, 127, 0, 127, 255, 0, 0, 0, 0 }, "DXT1 with three and a hole");
	const auto with = [](Bytes alpha, const Bytes &colour) {
		alpha.insert(alpha.end(), colour.begin(), colour.end());
		return alpha;
	};
	auto expected = Bytes{ 0, 0, 255, 0, 255, 0, 0, 51, 85, 0, 170, 170, 170, 0, 85, 255 };
	check(first_row(decode(make_dds(4, 4, 4, "DXT3", {}, 0, with({ 0x30, 0xfa, 0, 0, 0, 0, 0, 0 }, blue_red)), 4, 4), 4) == expected,
	      "DXT3 always has four colours");
	// Indices 0, 1, 2, 7 of eight levels, then of six and the two ends.
	const Bytes levels = { 0x88, 0x0e, 0, 0, 0, 0 };
	auto falling = levels, rising = levels;
	falling.insert(falling.begin(), { 210, 0 });
	rising.insert(rising.begin(), { 0, 100 });
	const auto alphas = [&](const Bytes &block) {
		const auto rgba = decode(make_dds(4, 4, 4, "DXT5", {}, 0, with(block, red_blue)), 4, 4);
		return Bytes{ rgba[3], rgba[7], rgba[11], rgba[15] };
	};
	check(alphas(falling) == Bytes{ 210, 0, 180, 30 } && alphas(rising) == Bytes{ 0, 100, 20, 255 }, "DXT5 alpha in both forms");
	const auto small = decode(make_dds(5, 1, 4, "DXT1", {}, 0, with(red_blue, blue_red)), 5, 1);
	check(first_row(small, 4) == four && Bytes(small.begin() + 16, small.end()) == Bytes{ 0, 0, 255, 255 }, "a size that is no multiple of four");
	check(decode(make_dds(1, 2, 0x41, none, { { 0xff0000, 0xff00, 0xff, 0xff000000u } }, 8, { 3, 2, 1, 4, 9, 9, 9, 9, 7, 6, 5, 8 }), 1, 2) ==
	      Bytes{ 1, 2, 3, 4, 5, 6, 7, 8 }, "32-bit colour with padded rows");
	check(decode(make_dds(1, 1, 0x40, none, { { 0x3ff, 0xffc00, 0x3ff00000, 0xc0000000u } }, 0, { 0xff, 0x03, 0, 0 }), 1, 1) ==
	      Bytes{ 255, 0, 0, 255 }, "masks of other widths, and no alpha without its flag");
}

struct Pack
{
	fs::path parent, root;

	Pack()
	{
		char name[] = "/tmp/parallel-n64-folder-XXXXXX";
		check(mkdtemp(name) != nullptr, "mkdtemp");
		parent = name;
		root = parent / "My Pack";
	}

	~Pack() { fs::remove_all(parent); }

	void add(const std::string &path, const Bytes &data) const
	{
		fs::create_directories((root / path).parent_path());
		std::ofstream(root / path, std::ios::binary).write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
	}
};

const Form RGBA = { 6, 8, 4, false }, GRAY = { 0, 8, 1, false }, RGB = { 2, 8, 3, false };

struct Loaded
{
	ReplacementProvider provider;

	explicit Loaded(const Pack &pack, const std::string &game = "GAME")
	{
		provider.set_game_name(game);
		provider.load_cache_dir(pack.root.string());
		provider.set_enabled(true);
	}

	// Empty when there is none.
	Bytes texture(uint64_t checksum, uint16_t formatsize) const
	{
		ReplacementImage image;
		return provider.decode_rgba8(checksum, formatsize, &image) ? image.rgba8 : Bytes();
	}
};

void test_names_and_kinds()
{
	Pack pack;
	pack.add("a/GAME#0000000A#0#2_all.png", encode_png(RGBA, 4, 4));
	pack.add("a/game#0000000b#2#1#12345678_ciByRGBA.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#0000000C#2#0#$_ciByRGBA.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#$#2#1#0000000D_ciByRGBA.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#0000000E#3#1_rgb.png", encode_png(RGB, 4, 4));
	pack.add("GAME#0000000E#3#1_a.png", encode_png(GRAY, 4, 4));
	pack.add("GAME#0000000F#3#1_rgb.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#00000010#4#1_all.png", encode_png(RGB, 4, 4));
	pack.add("GAME#00000011#2#1_ci.bmp", make_bmp(4, 2, 8, { 5, 6, 7, 8, 1, 2, 3, 4 }));
	// Not textures of this game, or not textures.
	pack.add("OTHER#00000020#0#2_all.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#00000021#0#2_a.png", encode_png(GRAY, 4, 4));
	pack.add("GAME#00000022#0#2_all.png", { 'n', 'o' });
	pack.add("GAME#00000023#0#2_all.png", encode_png(RGBA, 1, 3));
	pack.add("GAME#00000024#0#2_rgb.png", encode_png(RGB, 4, 4));
	pack.add("GAME#00000024#0#2_a.png", encode_png(GRAY, 4, 5));
	pack.add("GAME#00000025#0#2.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#0000026#0#2_all.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#00000000#0#2_all.png", encode_png(RGBA, 4, 4));
	pack.add("~!~off/GAME#00000027#0#2_all.png", encode_png(RGBA, 4, 4));
	pack.add(".hidden/GAME#00000028#0#2_all.png", encode_png(RGBA, 4, 4));
	pack.add("preview.png", encode_png(RGBA, 4, 4));

	const Loaded loaded(pack);
	check(loaded.provider.entry_count() == 8 && loaded.provider.rejected_path().empty(),
	      "eight textures, not " + std::to_string(loaded.provider.entry_count()));
	check(loaded.provider.loaded_path() == pack.root.string() && loaded.provider.has_phrb_compat_entries(), "they are the pack's");

	detail::ImageFileInfo info;
	Bytes plain, colour, alpha;
	check(detail::decode_image_file(encode_png(RGBA, 4, 4), info, plain) && detail::decode_image_file(encode_png(RGB, 4, 4), info, colour) &&
	      detail::decode_image_file(encode_png(GRAY, 4, 4), info, alpha), "the pictures decode");
	check(loaded.texture(0xa, 0x200) == plain && loaded.texture(0x123456780000000bull, 0x102) == plain &&
	      loaded.texture(0xc, 0x002) == plain && loaded.texture(0xd, 0x102) == plain,
	      "keys: texture, texture and palette, any palette, any texture");
	auto joined = colour, opaque = plain, intensity = colour;
	for (size_t i = 0; i < joined.size(); i += 4)
	{
		joined[i + 3] = alpha[i];
		opaque[i + 3] = 255;
		intensity[i + 3] = uint8_t((colour[i] + colour[i + 1] + colour[i + 2]) / 3);
	}
	check(loaded.texture(0xe, 0x103) == joined, "a picture in two files");
	check(loaded.texture(0xf, 0x103) == opaque, "a colour file alone is opaque");
	check(loaded.texture(0x10, 0x104) == intensity, "an opaque intensity texture gets its brightness as alpha");

	ReplacementPalette palette = {};
	palette.count = 256;
	palette.ia16 = true;
	for (unsigned i = 0; i < 256; i++)
		palette.words[i] = uint16_t(i << 8 | 0x80);
	ReplacementImage image;
	check(loaded.provider.decode_rgba8_compat_with_selector(0x11, 0x102, 0, &image, &palette) && image.rgba8[0] == 1 &&
	      image.rgba8[4 * 4] == 5 && image.rgba8[3] == 0x80, "palette indices take the game's palette, lowest row first");

	check(Loaded(pack, "SOMETHING ELSE").provider.entry_count() == 8, "without the game's own name the most common one counts");
}

void test_first_usable_file_wins()
{
	Pack pack;
	const auto name = std::string("GAME#0000000A#0#2_all.png");
	pack.add("b/" + name, encode_png(RGBA, 4, 4));
	pack.add("C/" + name, encode_png(RGBA, 8, 8));
	check(Loaded(pack).texture(0xa, 0x200).size() == 4 * 4 * 4, "the first in order, whatever the case of its folder");
	pack.add("A/" + name, { 1, 2, 3 });
	check(Loaded(pack).texture(0xa, 0x200).size() == 4 * 4 * 4, "a file that is no picture does not count");
	pack.add("A/" + name, encode_png(RGBA, 2, 2));
	check(Loaded(pack).texture(0xa, 0x200).size() == 2 * 2 * 4, "a folder is read where its name stands");
}

void test_md5_names()
{
	const std::string key = "0123456789ABCDEFfedcba9876543210";
	const uint8_t md5[16] = { 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10 };
	const auto other = [](char digit, const char *end) { return std::string(32, digit) + end; };
	Pack pack;
	pack.add("Maps/" + key + ".jpg", { 1, 2, 3 });
	pack.add("Menu/" + key + ".JPG", JPEG_GREY);
	pack.add("Weapons/" + key + ".png", encode_png(RGBA, 4, 4));
	pack.add(other('a', ".dds"), make_dds(4, 4, 4, "DXT1", {}, 0, Bytes(8)));
	pack.add(other('b', ".jpeg"), encode_png(RGBA, 1, 1));
	pack.add(other('c', ".png"), make_bmp(4, 2, 24, Bytes(24)));
	pack.add(other('d', " - Copy.png"), encode_png(RGBA, 4, 4));
	pack.add(other('d', "0.png"), encode_png(RGBA, 4, 4));
	pack.add(other('g', ".png"), encode_png(RGBA, 4, 4));
	pack.add("GAME#0000000A#0#2_all.png", encode_png(RGBA, 4, 4));
	const Loaded loaded(pack);
	check(loaded.provider.entry_count() == 3 && loaded.provider.has_jabo_entries() && !loaded.provider.has_phrb_compat_entries(),
	      "a folder with more MD5 names is a Project64 pack, whatever kind of picture its files are");
	ReplacementResolution found;
	ReplacementImage image;
	check(loaded.provider.resolve_jabo_candidate(md5, &found) && found.meta.repl_w == 21 && found.meta.repl_h == 18, "found by its MD5");
	const auto half = [&](unsigned from) {
		uint64_t value = 0;
		for (unsigned i = 0; i < 8; i++)
			value |= uint64_t(md5[from + i]) << (8 * i);
		return value;
	};
	check(loaded.provider.decode_rgba8_jabo(half(0), half(8), 0, &image) && image.rgba8.size() == 21 * 18 * 4,
	      "the first usable file of a key is shown");
	const auto list = loaded.provider.list_images(10000);
	check(list.size() == 3 && std::any_of(list.begin(), list.end(), [&](const ReplacementImageName &name) {
		return name.is_jabo && name.checksum64 == half(0) && name.selector_checksum64 == half(8) && name.width == 21;
	}), "and can be loaded before it is drawn");

	for (char c : { 'b', 'c', 'd', 'e' })
		pack.add("GAME#0000000" + std::string(1, c) + "#0#2_all.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#00000010#0#2_all.png", JPEG_GREY);
	pack.add("GAME#00000011#0#2_all.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#00000012#0#2_all.png", encode_png(RGBA, 4, 4));
	const Loaded rice(pack);
	check(rice.provider.entry_count() == 7 && !rice.provider.has_jabo_entries(),
	      "with more Rice names it is a Rice pack, in which only PNG counts as PNG");
}

Bytes read_index(const fs::path &path)
{
	std::ifstream file(path, std::ios::binary);
	return Bytes(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

void test_index_file()
{
	Pack pack;
	pack.add("GAME#0000000A#0#2_all.png", encode_png(RGBA, 4, 4));
	pack.add("GAME#0000000B#0#2_all.png", encode_png(RGBA, 4, 4));
	const auto index = pack.parent / "My Pack.index";
	check(Loaded(pack).provider.entry_count() == 2 && !fs::exists(index), "a pack that reads quickly gets no index file");

	// Made as a slow start makes it, with the second texture's size as given.
	detail::TextureFolder folder;
	check(folder.scan(pack.root.string(), "GAME", nullptr) == detail::TextureFolder::Result::Found, "scan");
	const auto index_with = [&](uint32_t second) {
		const uint32_t sizes[4] = { 4, 4, second, second };
		const uint32_t rest[4] = { 1, 2, folder.names_hash, uint32_t(crc32(0, reinterpret_cast<const Bytef *>(sizes), sizeof(sizes))) };
		Bytes data = { 'P', 'N', 'G', 'X' };
		for (const auto *part : { rest, sizes })
			data.insert(data.end(), reinterpret_cast<const uint8_t *>(part), reinterpret_cast<const uint8_t *>(part) + 16);
		return data;
	};
	const auto second_width = [&]() {
		ReplacementMeta meta;
		return Loaded(pack).provider.lookup(0xb, 0x200, &meta) ? meta.repl_w : 0;
	};
	const auto write = [&](const Bytes &bytes) {
		std::ofstream(index, std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
	};
	const auto data = index_with(8);
	write(data);
	check(second_width() == 8, "an index file made from these files is used");
	for (size_t i = 0; i < data.size(); i++)
	{
		auto bad = data;
		bad[i] ^= 0x41;
		write(bad);
		check(second_width() == 4, "a damaged index file is not used (byte " + std::to_string(i) + ")");
	}
	write(data);
	pack.add("GAME#0000000C#0#2_all.png", encode_png(RGBA, 4, 4));
	check(Loaded(pack).provider.entry_count() == 3 && second_width() == 4, "nor one from before a file was added");
	fs::remove(pack.root / "GAME#0000000C#0#2_all.png");

	write(index_with(0));
	check(Loaded(pack).provider.entry_count() == 2 && read_index(index) == index_with(4),
	      "a picture that could not be used before is read again, and the index file corrected");

	pack.add("GAME#0000000A#0#2_all.png", encode_png(RGBA, 8, 8));
	check(Loaded(pack).texture(0xa, 0x200).empty() && !fs::exists(index) &&
	      Loaded(pack).texture(0xa, 0x200).size() == 8 * 8 * 4,
	      "a picture replaced by one of another size removes the index file, and the next start shows it");
}

void test_nothing_to_load()
{
	Pack pack;
	pack.add("readme.txt", { 'x' });
	pack.add("preview.png", encode_png(RGBA, 4, 4));
	const Loaded empty(pack);
	check(empty.provider.entry_count() == 0 && empty.provider.rejected_path().empty(), "a folder without textures is no pack");
	pack.add("GAME#0000000A#0#2_all.png", { 1, 2, 3 });
	const Loaded broken(pack);
	check(broken.provider.rejected_path() == pack.root.string() && !broken.provider.rejected_reason().empty(),
	      "a pack without a usable texture is rejected with a reason");
	const std::atomic<bool> cancel{ true };
	check(load_hires_packages({ pack.root.string() }, &cancel, "GAME").status.rejected_path.empty(), "a cancelled read is no fault");
}
}

int main()
{
	test_png_forms();
	test_damaged_pictures();
	test_jpeg();
	test_dds();
	test_names_and_kinds();
	test_md5_names();
	test_first_usable_file_wins();
	test_index_file();
	test_nothing_to_load();
	std::cout << "emu_unit_hires_folder_pack_test: PASS\n";
}
