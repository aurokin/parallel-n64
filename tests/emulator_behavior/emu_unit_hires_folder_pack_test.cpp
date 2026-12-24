// SPDX-License-Identifier: MIT
// Packs that are folders of picture files: the PNG and BMP decoder, and which
// file becomes which texture. Packs come from anywhere, so damaged files are
// part of the job.
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_folder.hpp"
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_image_file.hpp"
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_replacement.hpp"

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
	test_names_and_kinds();
	test_first_usable_file_wins();
	test_index_file();
	test_nothing_to_load();
	std::cout << "emu_unit_hires_folder_pack_test: PASS\n";
}
