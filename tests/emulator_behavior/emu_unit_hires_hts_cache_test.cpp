// SPDX-License-Identifier: MIT
// Reading a pack in GLideN64's .hts form in place, the index file kept beside
// it, and unpacking the .htc form. Packs come from anywhere, so half of this is
// damaged input.
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/texture_replacement.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include <vector>
#include <zlib.h>

using namespace RDP;

namespace
{
constexpr uint32_t GL_RGB = 0x1907, GL_RGBA = 0x1908, GL_RGBA8 = 0x8058, GL_TEXFMT_GZ = 0x80000000u;
constexpr uint32_t GL_UNSIGNED_BYTE = 0x1401, GL_UNSIGNED_SHORT_5_6_5 = 0x8363;

void check(bool condition, const std::string &message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

using Bytes = std::vector<uint8_t>;

struct TempDir
{
	std::string path;

	TempDir()
	{
		char name[] = "/tmp/parallel-n64-hts-XXXXXX";
		check(mkdtemp(name) != nullptr, "mkdtemp");
		path = name;
	}

	~TempDir()
	{
		for (const auto &file : files())
			unlink((path + "/" + file).c_str());
		rmdir(path.c_str());
	}

	std::vector<std::string> files() const
	{
		std::vector<std::string> names;
		if (DIR *dir = opendir(path.c_str()))
		{
			while (auto *entry = readdir(dir))
				if (entry->d_name[0] != '.')
					names.push_back(entry->d_name);
			closedir(dir);
		}
		return names;
	}
};

template <typename T>
void append(Bytes &data, T value)
{
	const auto *bytes = reinterpret_cast<const uint8_t *>(&value);
	data.insert(data.end(), bytes, bytes + sizeof(value));
}

void write_file(const std::string &path, const Bytes &data)
{
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	file.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
	check(file.good(), "write " + path);
}

Bytes read_file(const std::string &path)
{
	std::ifstream file(path, std::ios::binary);
	return Bytes(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

struct Texture
{
	uint64_t checksum;
	uint16_t formatsize;
	uint32_t width, height, format, texture_format, pixel_type;
	Bytes pixels;
};

Bytes deflated(const Bytes &bytes)
{
	uLongf size = compressBound(uLong(bytes.size()));
	Bytes out(size);
	check(compress(out.data(), &size, bytes.data(), uLong(bytes.size())) == Z_OK, "compress");
	out.resize(size);
	return out;
}

const Bytes four_pixels = { 1, 2, 3, 255, 4, 5, 6, 255, 7, 8, 9, 128, 10, 11, 12, 0 };

std::vector<Texture> sample_textures()
{
	return {
		{ 0x0000000011111111ull, 3, 2, 2, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, four_pixels },
		{ 0xaaaabbbb22222222ull, 258, 2, 2, GL_RGBA8 | GL_TEXFMT_GZ, GL_RGBA, GL_UNSIGNED_BYTE, deflated(four_pixels) },
		{ 0x0000000033333333ull, 2, 2, 1, GL_RGB, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, { 0x00, 0xf8, 0x1f, 0x00 } },
	};
}

// `old_form`: the layout before GLideN64 gave its files a version, without a
// formatsize in the records.
Bytes make_cache(const std::vector<Texture> &textures, bool old_form = false)
{
	Bytes data;
	if (old_form)
		append(data, int32_t(0));
	else
	{
		append(data, uint32_t(0x08000000));
		append(data, int32_t(0));
	}
	const size_t index_field = data.size();
	append(data, uint64_t(0));
	std::vector<uint64_t> offsets;
	for (const auto &texture : textures)
	{
		offsets.push_back(data.size());
		append(data, texture.width);
		append(data, texture.height);
		append(data, texture.format);
		append(data, uint16_t(texture.texture_format));
		append(data, uint16_t(texture.pixel_type));
		append(data, uint8_t(1));
		if (!old_form)
			append(data, texture.formatsize);
		append(data, uint32_t(texture.pixels.size()));
		data.insert(data.end(), texture.pixels.begin(), texture.pixels.end());
	}
	const uint64_t index = data.size();
	memcpy(data.data() + index_field, &index, sizeof(index));
	append(data, int32_t(textures.size()));
	for (size_t i = 0; i < textures.size(); i++)
	{
		append(data, textures[i].checksum);
		append(data, offsets[i] | uint64_t(textures[i].formatsize) << 48);
	}
	return data;
}

// The .htc form: the same records, each after its key, in one gzip stream.
Bytes make_compressed_cache(const std::vector<Texture> &textures, bool old_form = false)
{
	Bytes data;
	if (!old_form)
		append(data, uint32_t(0x08000000));
	append(data, int32_t(0));
	for (const auto &texture : textures)
	{
		append(data, texture.checksum);
		append(data, texture.width);
		append(data, texture.height);
		append(data, texture.format);
		append(data, uint16_t(texture.texture_format));
		append(data, uint16_t(texture.pixel_type));
		append(data, uint8_t(1));
		if (!old_form)
			append(data, texture.formatsize);
		append(data, uint32_t(texture.pixels.size()));
		data.insert(data.end(), texture.pixels.begin(), texture.pixels.end());
	}
	return data;
}

Bytes gzipped(const Bytes &bytes)
{
	z_stream stream = {};
	check(deflateInit2(&stream, 6, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK, "deflateInit2");
	Bytes out(deflateBound(&stream, uLong(bytes.size())));
	stream.next_in = const_cast<uint8_t *>(bytes.data());
	stream.avail_in = uInt(bytes.size());
	stream.next_out = out.data();
	stream.avail_out = uInt(out.size());
	check(deflate(&stream, Z_FINISH) == Z_STREAM_END, "deflate");
	out.resize(stream.total_out);
	deflateEnd(&stream);
	return out;
}

void test_reads_both_forms()
{
	TempDir dir;
	const auto textures = sample_textures();
	for (bool old_form : { false, true })
	{
		const auto path = dir.path + "/pack.hts";
		write_file(path, make_cache(textures, old_form));
		ReplacementProvider provider;
		check(provider.load_cache_dir(path), "a cache loads");
		provider.set_enabled(true);
		check(provider.entry_count() == 3 && provider.loaded_path() == path && provider.has_phrb_compat_entries(),
		      "every texture is an entry of the draw-time key");
		ReplacementImage image;
		check(provider.decode_rgba8(textures[0].checksum, 3, &image) && image.rgba8 == four_pixels, "stored pixels");
		check(provider.decode_rgba8(textures[1].checksum, 258, &image) && image.rgba8 == four_pixels, "compressed pixels");
		check(provider.decode_rgba8(textures[2].checksum, 2, &image) &&
		      image.rgba8 == Bytes({ 255, 0, 0, 255, 0, 0, 255, 255 }), "16-bit pixels");
		check(dir.files() == std::vector<std::string>{ "pack.hts" }, "a pack that indexes quickly gets no index file");
	}
}

void test_leaves_out_unusable_textures()
{
	TempDir dir;
	const auto path = dir.path + "/pack.hts";
	const auto good = sample_textures();
	const std::vector<std::pair<const char *, std::function<void(Texture &)>>> faults = {
		{ "no width", [](Texture &t) { t.width = 0; } },
		{ "a size whose product overflows", [](Texture &t) { t.width = t.height = 0x10001; } },
		{ "a size no texture has", [](Texture &t) { t.width = 0x40000000; } },
		{ "fewer pixels than its size needs", [](Texture &t) { t.height = 3; } },
		{ "an unknown pixel type", [](Texture &t) { t.pixel_type = 0x1234; } },
		{ "compressed data too long for its size", [](Texture &t) { t.format |= GL_TEXFMT_GZ; t.pixels.resize(4096); } },
		{ "compressed data that is empty", [](Texture &t) { t.format |= GL_TEXFMT_GZ; t.pixels.clear(); } },
	};
	for (const auto &fault : faults)
	{
		auto textures = good;
		fault.second(textures[0]);
		write_file(path, make_cache(textures));
		ReplacementProvider provider;
		check(provider.load_cache_dir(path) && provider.entry_count() == 2 && provider.rejected_path().empty(),
		      std::string("a texture with ") + fault.first + " is left out alone");
	}
	auto textures = good;
	for (auto &texture : textures)
		texture.width = 0;
	write_file(path, make_cache(textures));
	ReplacementProvider provider;
	check(!provider.load_cache_dir(path) && provider.load_error() == ReplacementLoadStatus::Invalid &&
	      !provider.rejected_reason().empty(), "a cache without a usable texture is rejected with a reason");
}

// Loads and decodes everything; the result may be anything but a crash, a
// sanitizer report or an image of the wrong size.
void load_damaged(const std::string &path, const std::string &what)
{
	ReplacementProvider provider;
	const bool loaded = provider.load_cache_dir(path);
	check(loaded || !provider.rejected_reason().empty(), what + ": a rejected cache has a reason");
	provider.set_enabled(true);
	for (const auto &entry : provider.entries_)
	{
		ReplacementImage image;
		if (provider.decode_rgba8(entry.checksum64, entry.formatsize, &image))
			check(image.rgba8.size() == size_t(image.meta.repl_w) * image.meta.repl_h * 4, what + ": a decoded image has its size");
	}
}

void test_survives_damage()
{
	TempDir dir;
	const auto path = dir.path + "/pack.hts";
	for (bool old_form : { false, true })
	{
		const auto good = make_cache(sample_textures(), old_form);
		for (size_t size = 0; size < good.size(); size++)
		{
			write_file(path, Bytes(good.begin(), good.begin() + std::ptrdiff_t(size)));
			ReplacementProvider provider;
			check(!provider.load_cache_dir(path) && !provider.rejected_reason().empty(),
			      "a cache cut off at " + std::to_string(size) + " bytes is rejected");
		}
		for (size_t at = 0; at < good.size(); at++)
			for (const uint8_t value : { 0x00, 0x01, 0x7f, 0x80, 0xff })
			{
				auto bad = good;
				bad[at] = value;
				write_file(path, bad);
				load_damaged(path, "byte " + std::to_string(at) + " = " + std::to_string(value));
			}
	}
}

void test_index_file()
{
	TempDir dir;
	const auto path = dir.path + "/pack.hts", index = path + ".index";
	write_file(path, make_cache(sample_textures()));

	// Made as a slow first start makes it, but one texture short: which one a
	// load used can then be told from its count.
	struct stat info;
	check(stat(path.c_str(), &info) == 0, "stat");
	ReplacementProvider::ParsedPackage parsed;
	check(ReplacementProvider::parse_hts(path, nullptr, parsed) == ReplacementLoadStatus::Loaded, "the pack parses");
	ReplacementProvider::HtsIdentity pack;
	pack.size = uint64_t(info.st_size);
	pack.time = info.st_mtime;
	const auto bytes = read_file(path);
	uint64_t at = 0;
	memcpy(&at, bytes.data() + 8, 8);
	pack.index_crc32 = uint32_t(crc32(crc32(0, bytes.data(), 16), bytes.data() + at + 4, uInt(bytes.size() - at - 4)));
	auto entries = parsed.entries;
	entries.pop_back();
	ReplacementProvider::write_hts_index(path, pack, entries, 0);
	check(dir.files().size() == 2, "writing leaves the index file and no temporary one");

	const auto count = [&]() {
		ReplacementProvider provider;
		check(provider.load_cache_dir(path), "the pack loads whatever its index file holds");
		return provider.entry_count();
	};
	check(count() == 2, "an index file made from this pack is used");

	const auto good_index = read_file(index);
	for (size_t i = 0; i < good_index.size(); i++)
	{
		auto bad = good_index;
		bad[i] ^= 0x41;
		write_file(index, bad);
		// left_out is only a number for the log.
		if (i < 32 || i >= 36)
			check(count() == 3, "a damaged index file is not used (byte " + std::to_string(i) + ")");
	}
	write_file(index, Bytes(good_index.begin(), good_index.end() - 1));
	check(count() == 3, "an index file cut off is not used");

	// Right checksum, wrong contents: a texture beyond the end of the pack.
	entries[0].data_offset = pack.size;
	ReplacementProvider::write_hts_index(path, pack, entries, 0);
	check(count() == 3, "an index file that points outside the pack is not used");

	write_file(index, good_index);
	check(count() == 2, "the good index file is used again");
	const utimbuf later = { info.st_mtime + 10, info.st_mtime + 10 };
	check(utime(path.c_str(), &later) == 0 && count() == 3, "a pack changed since is read again");

	unlink(index.c_str());
	check(count() == 3, "deleting the index file costs only time");
	ReplacementProvider::write_hts_index(dir.path + "/missing/pack.hts", pack, parsed.entries, 0);
	check(dir.files().size() == 1, "a folder that cannot be written changes nothing");
}

void test_unpacks_compressed_form()
{
	TempDir dir;
	const auto textures = sample_textures();
	const auto path = dir.path + "/pack.htc", unpacked = path + ".unpacked";
	for (bool old_form : { false, true })
	{
		unlink(unpacked.c_str());
		write_file(path, gzipped(make_compressed_cache(textures, old_form)));
		for (const char *start : { "first", "second" })
		{
			ReplacementProvider provider;
			check(provider.load_cache_dir(path), std::string("a .htc loads at the ") + start + " start");
			provider.set_enabled(true);
			ReplacementImage image;
			check(provider.entry_count() == 3 && provider.has_phrb_compat_entries() &&
			      provider.decode_rgba8(textures[0].checksum, old_form ? 0 : 3, &image) && image.rgba8 == four_pixels &&
			      provider.decode_rgba8(textures[1].checksum, old_form ? 0 : 258, &image) && image.rgba8 == four_pixels,
			      "with all its pixels");
			check(provider.loaded_path() == path && provider.package_stats().front().path == path,
			      "messages name the pack, not its unpacked copy");
			check(dir.files().size() == 2, "one unpacked copy, no temporary file");
		}
	}

	// Which copy a start used can be told from its count.
	auto fewer = textures;
	fewer.pop_back();
	const auto count = [&]() {
		ReplacementProvider provider;
		check(provider.load_cache_dir(path), "the pack loads whatever lies beside it");
		return provider.entry_count();
	};
	struct stat before;
	check(stat(path.c_str(), &before) == 0, "stat");
	write_file(path, gzipped(make_compressed_cache(fewer)));
	const utimbuf later = { before.st_mtime + 10, before.st_mtime + 10 };
	check(utime(path.c_str(), &later) == 0 && count() == 2, "a pack changed since is unpacked again");
	const auto good = read_file(unpacked);
	write_file(unpacked, Bytes(good.begin(), good.end() - 1));
	check(count() == 2 && read_file(unpacked) == good, "an unpacked copy cut off is made again");

	const auto abandoned = unpacked + ".1.tmp", in_use = unpacked + ".2.tmp";
	write_file(abandoned, { 1 });
	write_file(in_use, { 1 });
	const utimbuf long_ago = { before.st_mtime - 7200, before.st_mtime - 7200 };
	check(utime(abandoned.c_str(), &long_ago) == 0 && unlink(unpacked.c_str()) == 0 && count() == 2 &&
	      access(abandoned.c_str(), F_OK) != 0 && access(in_use.c_str(), F_OK) == 0,
	      "the rest of an unpacking that was cut short is removed, one in progress is not");

	check(unlink(unpacked.c_str()) == 0 && mkdir(unpacked.c_str(), 0700) == 0, "a copy that cannot be replaced");
	const size_t files = dir.files().size();
	ReplacementProvider refused;
	check(!refused.load_cache_dir(path) && refused.rejected_reason().find("cannot be replaced") != std::string::npos &&
	      dir.files().size() == files, "says so and leaves no temporary file");
	check(rmdir(unpacked.c_str()) == 0, "rmdir");

	write_file(dir.path + "/pack.hts", make_cache(textures));
	ReplacementProvider provider;
	check(provider.load_cache_dir(dir.path) && provider.loaded_path() == dir.path + "/pack.hts" && provider.entry_count() == 3,
	      "the .hts beside a .htc is read instead");
}

void test_rejects_damaged_compressed_form()
{
	TempDir dir;
	const auto path = dir.path + "/pack.htc";
	const auto rejected = [&](const Bytes &bytes, const std::string &what) {
		write_file(path, bytes);
		ReplacementProvider provider;
		check(!provider.load_cache_dir(path) && !provider.rejected_reason().empty(), what + " is rejected with a reason");
		check(dir.files().size() == 1, what + " leaves nothing behind");
	};
	const auto plain = make_compressed_cache(sample_textures());
	const auto packed = gzipped(plain);
	for (size_t size = 0; size < packed.size(); size++)
		rejected(Bytes(packed.begin(), packed.begin() + std::ptrdiff_t(size)), "a .htc cut off at " + std::to_string(size));
	const size_t first_end = 8 + 8 + 23 + four_pixels.size();
	for (size_t size = 0; size < plain.size(); size++)
		if (size != first_end && size != first_end + 8 + 23 + deflated(four_pixels).size())
			rejected(gzipped(Bytes(plain.begin(), plain.begin() + std::ptrdiff_t(size))), "a stream that ends at " + std::to_string(size));
	for (size_t at = 10; at < packed.size(); at++)
	{
		// The last byte before the checksum ends in padding, which means nothing.
		if (at == packed.size() - 9)
			continue;
		auto bad = packed;
		bad[at] ^= 0x10;
		rejected(bad, "a .htc with byte " + std::to_string(at) + " changed");
	}
	auto huge = plain;
	memset(huge.data() + 8 + 8 + 19, 0xff, 4);
	rejected(gzipped(huge), "a texture of 4 GB");
}

void test_cancel()
{
	TempDir dir;
	const auto path = dir.path + "/pack.hts";
	write_file(path, make_cache(sample_textures()));
	const std::atomic<bool> cancel{ true };
	const auto packages = load_hires_packages({ path }, &cancel);
	check(!packages.provider && packages.status.rejected_path.empty(), "a cancelled read is neither a pack nor a fault");
	const auto compressed = dir.path + "/pack.htc";
	write_file(compressed, gzipped(make_compressed_cache(sample_textures())));
	const auto unpacking = load_hires_packages({ compressed }, &cancel);
	check(!unpacking.provider && unpacking.status.rejected_path.empty() && dir.files().size() == 2,
	      "cancelled unpacking leaves nothing behind");
}

// What can be loaded before a draw asks for it.
void test_list_of_images()
{
	TempDir dir;
	auto textures = sample_textures();
	// Its colours are the game's; the next has no format to look it up by.
	textures.insert(textures.begin(), { 0x44, 2, 2, 2, 0x80E5, 0x1900, GL_UNSIGNED_BYTE, { 1, 2, 3, 4 } });
	textures.push_back({ 0x55, 0, 2, 2, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, four_pixels });
	write_file(dir.path + "/a.hts", make_cache(textures));
	// Hides a texture of the first file.
	write_file(dir.path + "/b.hts", make_cache({ { 0x11111111, 3, 1, 2, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, Bytes(8) } }));
	ReplacementProvider provider;
	check(provider.load_cache_dir(dir.path), "load two caches");
	const auto list = provider.list_images(1000);
	check(list.size() == 3 && list[0].checksum64 == 0xaaaabbbb22222222ull && list[0].formatsize == 258 &&
	      list[1].checksum64 == 0x33333333 && list[1].width == 2 && list[1].height == 1 &&
	      list[2].checksum64 == 0x11111111 && list[2].width == 1 && !list[2].is_jabo,
	      "every image that a key alone leads to, once, in the order of the files");
	for (const auto &name : list)
	{
		ReplacementImage image;
		check(provider.decode_rgba8_compat_with_selector(name.checksum64, name.formatsize, name.selector_checksum64, &image, nullptr) &&
		      image.meta.repl_w == name.width && image.meta.repl_h == name.height, "which decodes by its name");
	}
	check(provider.list_images(4).empty(), "nothing of a pack that does not fit as a whole");
}

void test_package_beside_its_cache()
{
	TempDir dir;
	write_file(dir.path + "/pack.hts", make_cache(sample_textures()));
	write_file(dir.path + "/pack.phrb", { 1, 2, 3 });
	ReplacementProvider provider;
	check(!provider.load_cache_dir(dir.path) && provider.rejected_path() == dir.path + "/pack.phrb",
	      "a cache does not stand in for the package beside it");
}
}

int main()
{
	test_reads_both_forms();
	test_leaves_out_unusable_textures();
	test_survives_damage();
	test_index_file();
	test_unpacks_compressed_form();
	test_rejects_damaged_compressed_form();
	test_cancel();
	test_list_of_images();
	test_package_beside_its_cache();
	std::cout << "emu_unit_hires_hts_cache_test: PASS\n";
}
