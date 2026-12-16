// The hi-res texture dump's pieces that need no GPU (ADR-0038): the file name
// that carries a lookup key, the RGBA8 decode of a keyed view, where the
// frontend writes, when it says a pack leaves nothing to dump, and the
// writer's PNG and no-clobber rules. The renderer
// path and the convert-and-reload round trip are covered on lavapipe by
// emu.unit.hires_dump_roundtrip_lavapipe.
#include "mupen64plus-video-paraLLEl/rdp_hires_dump_writer.hpp"
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_runtime_policy.hpp"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <unistd.h>

using namespace RDP;
using namespace RDP::detail;

static unsigned failures;

static void check(bool condition, const std::string &message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		failures++;
	}
}

// RDRAM holds big-endian bytes in host-order 32-bit words.
static void put8(std::vector<uint8_t> &rdram, uint32_t address, uint8_t value)
{
	rdram[address ^ 3u] = value;
}

static std::vector<uint8_t> rgba(std::initializer_list<uint8_t> bytes)
{
	return bytes;
}

static std::vector<uint8_t> decode(const std::vector<uint8_t> &rdram, uint32_t width, uint32_t height,
                                   uint32_t stride, TextureFormat fmt, TextureSize siz,
                                   const ReplacementPalette *palette = nullptr)
{
	HiresCompatView view;
	view.address = 0x100;
	view.width = width;
	view.height = height;
	view.row_stride = stride;
	std::vector<uint8_t> out;
	if (!decode_hires_dump_rgba8(rdram.data(), rdram.size(), view, fmt, siz, palette, out))
		return {};
	return out;
}

static void test_file_names()
{
	// Field order and widths are the converter's (tools/hires_pack_loose_png.py);
	// the palette field appears exactly when the key has one.
	check(hires_dump_file_name("SUPER MARIO 64", 0x1234abcdull, formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16)) ==
	      "SUPER MARIO 64#1234ABCD#0#2_all.png", "RGBA16 name");
	check(hires_dump_file_name("PAPER MARIO", 0xaaaabbbb0000002full, formatsize_key(TextureFormat::CI, TextureSize::Bpp4)) ==
	      "PAPER MARIO#0000002F#2#0#AAAABBBB_all.png", "CI4 name carries the palette CRC");
	check(hires_dump_file_name("X", 0xaaaabbbb00000000ull, 2).empty(), "zero texture CRC has no name");
	check(hires_dump_file_name("", 1, 2).empty(), "no ROM name, no file name");
}

static void test_decode()
{
	std::vector<uint8_t> rdram(0x1000);
	// RGBA16 5551, two texels: pure red opaque, pure blue transparent.
	put8(rdram, 0x100, 0xf8);
	put8(rdram, 0x101, 0x01);
	put8(rdram, 0x102, 0x00);
	put8(rdram, 0x103, 0x3e);
	check(decode(rdram, 2, 1, 4, TextureFormat::RGBA, TextureSize::Bpp16) ==
	      rgba({ 255, 0, 0, 255, 0, 0, 255, 0 }), "RGBA16 decode and byte order");

	// RGBA32 is bytes R, G, B, A; the second row starts one stride on.
	for (uint32_t i = 0; i < 4; i++)
	{
		put8(rdram, 0x100 + i, uint8_t(0x10 + i));
		put8(rdram, 0x110 + i, uint8_t(0x20 + i));
	}
	check(decode(rdram, 1, 2, 0x10, TextureFormat::RGBA, TextureSize::Bpp32) ==
	      rgba({ 0x10, 0x11, 0x12, 0x13, 0x20, 0x21, 0x22, 0x23 }), "RGBA32 decode and row stride");

	// IA16: intensity then alpha. IA8: 4-bit each. I8: alpha is intensity.
	put8(rdram, 0x100, 0x80);
	put8(rdram, 0x101, 0x40);
	check(decode(rdram, 1, 1, 2, TextureFormat::IA, TextureSize::Bpp16) == rgba({ 0x80, 0x80, 0x80, 0x40 }), "IA16");
	put8(rdram, 0x100, 0xa5);
	check(decode(rdram, 1, 1, 1, TextureFormat::IA, TextureSize::Bpp8) == rgba({ 0xaa, 0xaa, 0xaa, 0x55 }), "IA8");
	check(decode(rdram, 1, 1, 1, TextureFormat::I, TextureSize::Bpp8) == rgba({ 0xa5, 0xa5, 0xa5, 0xa5 }), "I8");

	// 4-bit: the high nibble is the even texel. IA4 is 3-bit I, 1-bit A.
	put8(rdram, 0x100, 0xf6);
	check(decode(rdram, 2, 1, 1, TextureFormat::I, TextureSize::Bpp4) ==
	      rgba({ 0xff, 0xff, 0xff, 0xff, 0x66, 0x66, 0x66, 0x66 }), "I4 nibble order");
	check(decode(rdram, 2, 1, 1, TextureFormat::IA, TextureSize::Bpp4) ==
	      rgba({ 0xff, 0xff, 0xff, 0xff, 0x6d, 0x6d, 0x6d, 0 }), "IA4");

	// CI4 through a 16-entry bank, CI8 through IA16 entries.
	ReplacementPalette bank;
	bank.count = 16;
	bank.words[0xf] = 0x07c1; // RGBA16 green, opaque
	bank.words[0x6] = 0x003e; // RGBA16 blue, transparent
	check(decode(rdram, 2, 1, 1, TextureFormat::CI, TextureSize::Bpp4, &bank) ==
	      rgba({ 0, 255, 0, 255, 0, 0, 255, 0 }), "CI4 through the bank");
	ReplacementPalette full;
	full.count = 256;
	full.ia16 = true;
	full.words[0xf6] = 0x9030;
	check(decode(rdram, 1, 1, 1, TextureFormat::CI, TextureSize::Bpp8, &full) == rgba({ 0x90, 0x90, 0x90, 0x30 }),
	      "CI8 through IA16 entries");

	check(decode(rdram, 1, 1, 1, TextureFormat::CI, TextureSize::Bpp8).empty(), "CI without a TLUT is declined");
	check(decode(rdram, 1, 1, 1, TextureFormat::CI, TextureSize::Bpp8, &bank).empty(), "CI8 needs 256 entries");
	check(decode(rdram, 2, 1, 4, TextureFormat::YUV, TextureSize::Bpp16).empty(), "YUV is declined");
	check(decode(rdram, 1, 1, 1, TextureFormat::RGBA, TextureSize::Bpp8).empty(), "RGBA8-bit is declined");
}

static void test_directories()
{
	// Beside the pack root, not inside it: nothing under parallel-n64/hires/,
	// which the pack search lists.
	const std::string dir = resolve_hires_dump_directory("/sys", "SUPER MARIO 64", nullptr);
	check(dir == "/sys/parallel-n64/hires-dump/SUPER MARIO 64", "beside the pack root, by ROM name");
	check(dir.rfind("/sys/parallel-n64/hires/", 0) != 0, "outside the pack listing");
	check(resolve_hires_dump_directory("/sys", "SUPER MARIO 64", "/scratch/d") == "/scratch/d", "override is exact");
	check(resolve_hires_dump_directory("/sys", "SUPER MARIO 64", "") == "/sys/parallel-n64/hires-dump/SUPER MARIO 64",
	      "empty override ignored");
	check(resolve_hires_dump_directory("/sys", "", "/scratch/d").empty(), "no ROM name, no dump");
	check(resolve_hires_dump_directory("", "SUPER MARIO 64", nullptr).empty(), "no system directory, no dump");
}

// update(dumping, pack attached, pack has draw-time keys)
static void test_scope_notice()
{
	HiresDumpScopeNotice notice;
	check(!notice.update(false, true, false), "option off: silent");
	check(!notice.update(true, false, false), "no pack: silent, everything is dumped");
	check(!notice.update(true, true, true), "pack with compat or Jabo entries: silent");

	const char *line = notice.update(true, true, false);
	check(line && std::strstr(line, "nothing will be dumped") && std::strstr(line, "no compat or Jabo entries"),
	      "upload-lane-only pack: says nothing will be dumped and why");
	check(line && std::strchr(line, '\n') == line + std::strlen(line) - 1, "one line");
	check(!notice.update(true, true, false), "said once while the state holds");

	check(!notice.update(false, true, false), "option off clears it");
	check(notice.update(true, true, false), "said again when the state begins again");
	check(!notice.update(true, true, true), "a compat pack clears it");
	check(notice.update(true, true, false), "and an upload-lane pack brings it back");
}

static std::string read_file(const std::string &path)
{
	std::ifstream file(path, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(file), {});
}

static void test_writer(const std::string &root)
{
	const std::string dir = root + "/a/b";
	const std::string existing_name = hires_dump_file_name("GAME", 0x22222222, 0x200);
	{
		HiresDumpWriter writer(dir, "GAME");
		writer.wait_idle();
		check(!hires_dump_is_directory(root + "/a"), "nothing is created before the first texture");
	}
	check(!hires_dump_is_directory(root + "/a"), "a writer that wrote nothing leaves no directory");

	check(hires_dump_make_directories(dir), "mkdir -p");
	{
		std::ofstream edited(dir + "/" + existing_name, std::ios::binary);
		edited << "author's edit";
	}
	HiresDumpWriter writer(dir, "GAME");
	HiresDumpTexture one;
	one.checksum64 = 0x11111111;
	one.formatsize = 0x200;
	one.width = 2;
	one.height = 1;
	one.rgba8 = rgba({ 1, 2, 3, 4, 5, 6, 7, 8 });
	HiresDumpTexture two = one;
	two.checksum64 = 0x22222222;
	check(writer.submit(one) && writer.submit(two), "submit");
	writer.wait_idle();
	const auto stats = writer.stats();
	check(stats.written == 1 && stats.existing == 1 && stats.failed == 0, "one written, one left alone");
	check(read_file(dir + "/" + existing_name) == "author's edit", "an existing file is never overwritten");

	const std::string png = read_file(dir + "/" + hires_dump_file_name("GAME", 0x11111111, 0x200));
	check(png.size() > 8 && !memcmp(png.data(), "\x89PNG\r\n\x1a\n", 8), "PNG signature");
	check(access((dir + "/" + hires_dump_file_name("GAME", 0x11111111, 0x200) + ".part").c_str(), F_OK) != 0,
	      "no partial file left");
	// IHDR: 2x1, 8-bit RGBA; IDAT inflates to filter byte 0 and the pixels.
	check(png.compare(12, 4, "IHDR") == 0 && png[19] == 2 && png[23] == 1 && png[24] == 8 && png[25] == 6, "IHDR");
	const size_t idat = png.find("IDAT");
	check(idat != std::string::npos, "IDAT present");
	if (idat != std::string::npos)
	{
		const auto *p = reinterpret_cast<const uint8_t *>(png.data()) + idat - 4;
		const uint32_t length = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
		std::vector<uint8_t> raw(9);
		uLongf raw_size = uLongf(raw.size());
		check(uncompress(raw.data(), &raw_size, p + 8, length) == Z_OK && raw_size == 9 &&
		      raw == rgba({ 0, 1, 2, 3, 4, 5, 6, 7, 8 }), "IDAT holds the pixels unfiltered");
	}
}

int main()
{
	test_file_names();
	test_decode();
	test_directories();
	test_scope_notice();

	const char *tmp_root = getenv("TMPDIR");
	std::string dir_template = std::string(tmp_root && *tmp_root ? tmp_root : "/tmp") + "/emu-hires-dump-XXXXXX";
	std::vector<char> dir_buf(dir_template.begin(), dir_template.end());
	dir_buf.push_back('\0');
	const char *root = mkdtemp(dir_buf.data());
	check(root != nullptr, "mkdtemp");
	if (root)
	{
		test_writer(root);
		std::string cleanup = std::string("rm -rf '") + root + "'";
		if (system(cleanup.c_str()) != 0)
			std::cerr << "warning: could not remove " << root << '\n';
	}

	if (failures)
		return 1;
	std::cout << "hires dump: names, decode, directories and writer\n";
	return 0;
}
