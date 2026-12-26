// SPDX-License-Identifier: MIT
//
// The footprint clamp of upscaled, replaced texture rectangles
// (tex_rect_replaced_clamp.h, hires_footprint_taps), through the real
// renderer on lavapipe.
//
// Two RGBA16 textures, each with a one-record pack that replaces it at twice
// its size (r = 2):
// - the atlas: a 16x16 tile, wrapping every 16 texels, whose texels 2..9 on
//   both axes are the art and every other texel a marker. The replacement's
//   art blocks are a ramp with blue 0; its marker blocks are white. Every case
//   on it draws a rectangle whose native samples read only art texels.
// - the wrap: an 8x8 tile, wrapping every 8 texels, all art. The replacement
//   rises along S in red and along T in green, so the texel after the last of
//   a period is the darkest. Its cases draw exactly one period.
//
// Each case is drawn into its own 32-bit colour image and scanned out with
// every VI filter off, with the pack off and on, at 1x and upscaled. Native
// texture rectangles stay on (the default): unreplaced rectangles are snapped,
// replaced 1- and 2-cycle ones are drawn unsnapped (ADR-0011).
//
// Upscaled, pack on, the clamp holds the replacement filter to the texels of
// the rectangle's native footprint:
// - atlas: no sample shows marker blue;
// - wrap: red never falls along a row and green never falls down a column,
//   which a tap across the period's end would make it do;
// - the last native pixel keeps replacement detail: its samples in a row are
//   not all equal, as a screen-space clamp would make them.
// - it covers exactly the native pixels the 1x pass draws, also where its
//   edges lie between pixels (rdp_hires_tex_rect_policy.hpp).
// - a filtered draw at one or more texels per pixel shows the replacement where the 1x
//   pass shows its texels: output sample j of N in a native pixel shows the
//   point (j + 1/2)/N of the way through that pixel's step (ADR-0010), also
//   across the joins of rectangles that show the parts of one picture.
// Without the clamp the far edge's taps reach the next native texel's
// replacement block, and point draws with r below the factor, or samples past a
// fractional edge, reach it on both sides.
//
// The clamp acts only on replaced tiles above 1x, so the pack-off images at
// every factor and the pack-on image at 1x must match digests pinned from the
// renderer before the clamp. --print-digests prints them instead of checking.
//
// Exit 77 (skip) when no lavapipe ICD is installed. The test never selects a
// hardware driver.
#include "rdp_device.hpp"
#include "texture_keying.hpp"
#include "context.hpp"
#include "device.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace RDP;

namespace
{
#pragma pack(push, 1)
struct PHRBHeader
{
	char magic[4];
	uint32_t version;
	uint32_t record_count;
	uint32_t asset_count;
	uint32_t record_table_offset;
	uint32_t asset_table_offset;
	uint32_t string_table_offset;
	uint32_t blob_offset;
};

struct PHRBRecordV4
{
	uint32_t policy_key_offset;
	uint32_t sampled_object_id_offset;
	uint32_t record_flags;
	uint32_t fmt;
	uint32_t siz;
	uint32_t tex_offset;
	uint32_t stride;
	uint32_t width;
	uint32_t height;
	uint32_t formatsize;
	uint32_t sampled_low32;
	uint32_t sampled_entry_pcrc;
	uint32_t sampled_sparse_pcrc;
	uint32_t asset_candidate_count;
};

struct PHRBAssetV7
{
	uint32_t record_index;
	uint32_t replacement_id_offset;
	uint32_t legacy_source_path_offset;
	uint32_t rgba_rel_path_offset;
	uint32_t variant_group_id_offset;
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint32_t texture_format;
	uint32_t pixel_type;
	uint32_t legacy_formatsize;
	uint64_t selector_checksum64;
	uint64_t legacy_checksum64;
	uint64_t rgba_blob_offset;
	uint64_t rgba_blob_size;
};
#pragma pack(pop)

constexpr uint32_t GL_RGBA8 = 0x8058;
constexpr uint16_t GL_RGBA = 0x1908;
constexpr uint16_t GL_UNSIGNED_BYTE = 0x1401;
constexpr uint32_t PHRB_RECORD_FLAG_RUNTIME_READY = 1u << 0;

constexpr size_t RDRAM_SIZE = 8 * 1024 * 1024;
constexpr unsigned FB_WIDTH = 320;
// Every case draws within the top VIEW_ROWS rows of its colour image, and only
// those are read back: the images sit FB_SPACING apart, closer than a whole
// 320x240 image, so the rows below show other cases' memory.
constexpr unsigned VIEW_ROWS = 32;
constexpr uint32_t FB_SPACING = 0x10000;
static_assert(VIEW_ROWS * FB_WIDTH * 4 <= FB_SPACING, "a view must fit its spacing");
constexpr unsigned REPL_SCALE = 2; // replacement texels per native texel

struct Texture
{
	const char *name;
	uint32_t addr;
	unsigned dim;       // square, RGBA16
	unsigned mask_bits; // wrap period 1 << mask_bits
};

const Texture ATLAS = { "atlas", 0x100000, 16, 4 };
const Texture WRAP = { "wrap", 0x101000, 8, 3 };
constexpr unsigned ART_LO = 2, ART_HI = 9; // the atlas's art texels on both axes

unsigned failures;

void fail(const std::string &message)
{
	fprintf(stderr, "FAIL: %s\n", message.c_str());
	failures++;
}

uint16_t rgba16(unsigned r, unsigned g, unsigned b)
{
	return uint16_t((r << 11) | (g << 6) | (b << 1) | 1u);
}

// RDRAM holds big-endian halfwords in host-order 32-bit words.
void write16(uint8_t *rdram, uint32_t addr, uint16_t value)
{
	memcpy(rdram + (addr ^ 2u), &value, sizeof(value));
}

bool atlas_art(unsigned s, unsigned t)
{
	return s >= ART_LO && s <= ART_HI && t >= ART_LO && t <= ART_HI;
}

// The native texels: a ramp (blue 0) on art, white markers elsewhere.
uint16_t native_texel(const Texture &tex, unsigned s, unsigned t)
{
	if (&tex == &ATLAS && !atlas_art(s, t))
		return rgba16(31, 31, 31);
	return rgba16(3 + 3 * s, 3 + 3 * t, 0);
}

// Replacement texel (u, v) of native texel (u / 2, v / 2). Every replacement
// texel of a row has its own red and every one of a column its own green, and
// both rise with u and v, so the detail inside a native texel is visible.
void replacement_texel(const Texture &tex, unsigned u, unsigned v, uint8_t *p)
{
	if (&tex == &ATLAS && !atlas_art(u / REPL_SCALE, v / REPL_SCALE))
	{
		p[0] = p[1] = p[2] = p[3] = 0xff;
		return;
	}
	// The art starts at replacement texel 4 in the atlas and 0 in the wrap; both ramps end at 218.
	const unsigned first = &tex == &ATLAS ? ART_LO * REPL_SCALE : 0;
	p[0] = uint8_t(8 + 14 * (u - first));
	p[1] = uint8_t(8 + 14 * (v - first));
	p[2] = 0;
	p[3] = 0xff;
}

// One record keyed as LoadTile keys a dim x dim RGBA16 load at TMEM 0, one RGBA8 asset.
bool write_pack(const std::string &path, uint32_t texture_crc, unsigned dim, const std::vector<uint8_t> &rgba)
{
	const std::string strings = std::string("policy") + '\0' + "replacement" + '\0' + "sampled" + '\0';
	PHRBHeader header = {};
	memcpy(header.magic, "PHRB", 4);
	header.version = 7;
	header.record_count = 1;
	header.asset_count = 1;
	header.record_table_offset = sizeof(PHRBHeader);
	header.asset_table_offset = header.record_table_offset + sizeof(PHRBRecordV4);
	header.string_table_offset = header.asset_table_offset + sizeof(PHRBAssetV7);
	header.blob_offset = header.string_table_offset + uint32_t(strings.size());

	const uint16_t formatsize = formatsize_key(TextureFormat::RGBA, TextureSize::Bpp16);
	PHRBRecordV4 record = {};
	record.sampled_object_id_offset = uint32_t(strlen("policy") + 1 + strlen("replacement") + 1);
	record.record_flags = PHRB_RECORD_FLAG_RUNTIME_READY;
	record.fmt = uint32_t(TextureFormat::RGBA);
	record.siz = uint32_t(TextureSize::Bpp16);
	record.tex_offset = 0;
	record.stride = dim * 2;
	record.width = dim;
	record.height = dim;
	record.formatsize = formatsize;
	record.sampled_low32 = texture_crc;
	record.asset_candidate_count = 1;

	PHRBAssetV7 asset = {};
	asset.replacement_id_offset = uint32_t(strlen("policy") + 1);
	asset.width = dim * REPL_SCALE;
	asset.height = dim * REPL_SCALE;
	asset.format = GL_RGBA8;
	asset.texture_format = GL_RGBA;
	asset.pixel_type = GL_UNSIGNED_BYTE;
	asset.legacy_formatsize = formatsize;
	asset.legacy_checksum64 = texture_crc;
	asset.rgba_blob_size = rgba.size();

	std::ofstream file(path, std::ios::binary);
	file.write(reinterpret_cast<const char *>(&header), sizeof(header));
	file.write(reinterpret_cast<const char *>(&record), sizeof(record));
	file.write(reinterpret_cast<const char *>(&asset), sizeof(asset));
	file.write(strings.data(), std::streamsize(strings.size()));
	file.write(reinterpret_cast<const char *>(rgba.data()), std::streamsize(rgba.size()));
	return bool(file);
}

std::string find_lavapipe_icd()
{
	if (const char *env = getenv("VK_LAVAPIPE_ICD"))
		if (access(env, R_OK) == 0)
			return env;
	for (const char *path : { "/usr/share/vulkan/icd.d/lvp_icd.json", "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json",
	                          "/usr/share/vulkan/icd.d/lvp_icd.aarch64.json", "/etc/vulkan/icd.d/lvp_icd.json" })
		if (access(path, R_OK) == 0)
			return path;
	return {};
}

void enqueue(CommandProcessor &cp, std::initializer_list<uint32_t> words)
{
	std::vector<uint32_t> w(words);
	cp.enqueue_command(unsigned(w.size()), w.data());
}

enum class Check
{
	NoMarker, // atlas: no sample shows marker blue
	Rising    // wrap: red never falls along a row, green never down a column
};

struct Case
{
	const char *name;
	const Texture *tex;
	// Rectangle edges in quarter pixels (u10.2).
	unsigned xh, yh, xl, yl;
	unsigned s0, t0;     // s10.5
	uint16_t dsdx, dtdy; // s5.10
	bool bilinear;
	bool two_cycle;
	unsigned hires_filter; // 0 nearest, 1 linear, 2 trilinear (the default)
	Check check;
	// The native pixels the 1x pass shades; with detail set, the samples of
	// each row of the last native column must not all be equal.
	unsigned x_first, x_last, y_first, y_last;
	bool detail;
};

constexpr uint16_t ONE = 0x400, TWO = 0x800, MINUS_ONE = 0xfc00;

const Case cases[] = {
	// 8x8 pixels over atlas art texels 2..9.
	{ "bilinear", &ATLAS, 32, 32, 64, 64, 2 << 5, 2 << 5, ONE, ONE, true, false, 2, Check::NoMarker, 8, 15, 8, 15, true },
	{ "bilinear 2-cycle", &ATLAS, 32, 32, 64, 64, 2 << 5, 2 << 5, ONE, ONE, true, true, 2, Check::NoMarker, 8, 15, 8, 15,
	  true },
	{ "bilinear linear filter", &ATLAS, 32, 32, 64, 64, 2 << 5, 2 << 5, ONE, ONE, true, false, 1, Check::NoMarker, 8, 15,
	  8, 15, true },
	{ "point", &ATLAS, 32, 32, 64, 64, 2 << 5, 2 << 5, ONE, ONE, false, false, 2, Check::NoMarker, 8, 15, 8, 15, false },
	// S runs backwards from texel 9 to texel 2.
	{ "negative dsdx", &ATLAS, 32, 32, 64, 64, 9 << 5, 2 << 5, MINUS_ONE, ONE, true, false, 2, Check::NoMarker, 8, 15, 8,
	  15, false },
	// Two texels per pixel: native S 2, 4, 6, 8.
	{ "minified", &ATLAS, 32, 32, 48, 64, 2 << 5, 2 << 5, TWO, ONE, true, false, 2, Check::NoMarker, 8, 11, 8, 15, false },
	// Edges at 8.5 and 16.5: the 1x pass shades pixels 9..16, which sample texels 2..9.
	{ "fractional edges", &ATLAS, 34, 34, 66, 66, 48, 1 << 5, ONE, ONE, true, false, 2, Check::NoMarker, 9, 16, 9, 16,
	  false },
	{ "fractional edges point", &ATLAS, 34, 34, 66, 66, 48, 1 << 5, ONE, ONE, false, false, 2, Check::NoMarker, 9, 16, 9,
	  16, false },
	{ "fractional edges nearest", &ATLAS, 34, 34, 66, 66, 48, 1 << 5, ONE, ONE, false, false, 0, Check::NoMarker, 9, 16,
	  9, 16, false },
	// One whole period of the wrapping tile, texels 0..7 on both axes.
	{ "wrap bilinear", &WRAP, 32, 32, 64, 64, 0, 0, ONE, ONE, true, false, 2, Check::Rising, 8, 15, 8, 15, true },
	{ "wrap point", &WRAP, 32, 32, 64, 64, 0, 0, ONE, ONE, false, false, 2, Check::Rising, 8, 15, 8, 15, false },
	// Edges at 8.5 and 16.5: S is 0.5 at the first native column, and T, which starts at the row containing the
	// top edge, is 0 at the first native row (an origin of -1), so the native samples read texels 0..7.
	{ "wrap fractional edges", &WRAP, 34, 34, 66, 66, 0, 0xffe0, ONE, ONE, false, false, 2, Check::Rising, 9, 16, 9, 16,
	  false },
};

// Four rectangles that show the four quarters of the atlas's art next to each
// other, as games draw a picture larger than TMEM. Upscaled, the art must go
// through the joins without a doubled or a missing sample.
struct Join
{
	const char *name;
	int step; // native texels a pixel on both axes, negative mirrored
};

const Join joins[] = { { "joined", 1 }, { "joined minified", 2 }, { "joined mirrored", -1 },
	                   { "joined mirrored minified", -2 } };

constexpr unsigned JOIN_FIRST = 8; // the first native pixel on both axes

unsigned join_pixels(const Join &j)
{
	return (ART_HI - ART_LO + 1) / 2 / unsigned(std::abs(j.step));
}

Case join_piece(const Join &j, unsigned column, unsigned row)
{
	const unsigned n = join_pixels(j), half = (ART_HI - ART_LO + 1) / 2;
	const auto origin = [&](unsigned piece) {
		return (j.step > 0 ? ART_LO + piece * half : ART_HI - piece * half) << 5;
	};
	const unsigned x = JOIN_FIRST + column * n, y = JOIN_FIRST + row * n;
	return { j.name, &ATLAS, x << 2, y << 2, (x + n) << 2, (y + n) << 2, origin(column), origin(row),
		     uint16_t(j.step * 1024), uint16_t(j.step * 1024), true, false, 2, Check::NoMarker, x, x + n - 1, y, y + n - 1, false };
}

void draw(CommandProcessor &cp, const Case &c, uint32_t fb_addr)
{
	const Texture &tex = *c.tex;
	const uint32_t rgba = 0, b16 = 2, b32 = 3;
	const uint32_t line = tex.dim * 2 / 8;
	const uint32_t hi = (tex.dim - 1) << 2;
	enqueue(cp, { (0x3fu << 24) | (rgba << 21) | (b32 << 19) | (FB_WIDTH - 1), fb_addr });             // SetColorImage
	enqueue(cp, { (0x2du << 24), ((FB_WIDTH << 2) << 12) | (VIEW_ROWS << 2) });                        // SetScissor
	// SetOtherModes: 1- or 2-cycle, bilinear or point, bi_lerp 0/1, no dither; blender passes the pixel through.
	enqueue(cp, { (0x2fu << 24) | (c.two_cycle ? 1u << 20 : 0u) | (c.bilinear ? 1u << 13 : 0u) | (1u << 11) |
	              (1u << 10) | (3u << 6) | (3u << 4), 0 });
	// SetCombine: colour and alpha = TEXEL0 in both cycles (in the second cycle that is the texel of tile + 1).
	enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
	              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (1u << 9) |
	              (1u << 6) | (7u << 3) | 1u });
	enqueue(cp, { (0x3du << 24) | (rgba << 21) | (b16 << 19) | (tex.dim - 1), tex.addr });            // SetTextureImage
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), 7u << 24 });                // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                                                    // SyncLoad
	enqueue(cp, { 0x34u << 24, (7u << 24) | (hi << 12) | hi });                                         // LoadTile 7
	enqueue(cp, { 0x27u << 24, 0 });                                                                    // SyncPipe
	// Tiles 0 and 1: the same texels, wrapping with the texture's period on both axes.
	const uint32_t wrap = (tex.mask_bits << 14) | (tex.mask_bits << 4);
	for (uint32_t tile : { 0u, 1u })
	{
		enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), (tile << 24) | wrap });  // SetTile
		enqueue(cp, { 0x32u << 24, (tile << 24) | (hi << 12) | hi });                                   // SetTileSize
	}
	enqueue(cp, { 0x28u << 24, 0 });                                                                    // SyncTile
	enqueue(cp, { (0x24u << 24) | (c.xl << 12) | c.yl, (c.xh << 12) | c.yh, (c.s0 << 16) | c.t0,
	              (uint32_t(c.dsdx) << 16) | c.dtdy });                                                 // TextureRectangle
	enqueue(cp, { 0x29u << 24, 0 });                                                                    // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// The scanout of the colour image at fb_addr: NTSC 320x240 timing, RGBA8888,
// every VI filter off. Each colour-image sample appears in two output columns.
// With a pack loaded this reads the presented pass, where replacements are drawn.
std::vector<RGBA> scan(CommandProcessor &cp, uint32_t fb_addr, unsigned &width, unsigned &height)
{
	cp.set_vi_register(VIRegister::Control, VI_CONTROL_TYPE_RGBA8888_BIT | VI_CONTROL_AA_MODE_RESAMP_REPLICATE_BIT);
	cp.set_vi_register(VIRegister::Origin, fb_addr);
	cp.set_vi_register(VIRegister::Width, FB_WIDTH);
	cp.set_vi_register(VIRegister::VSync, 0x20d);
	cp.set_vi_register(VIRegister::HSync, 0xc15);
	cp.set_vi_register(VIRegister::Leap, 0x0c150c15);
	cp.set_vi_register(VIRegister::HStart, 0x006c02ec);
	cp.set_vi_register(VIRegister::VStart, 0x002501ff);
	cp.set_vi_register(VIRegister::VBurst, 0x000e0204);
	cp.set_vi_register(VIRegister::XScale, 0x200);
	cp.set_vi_register(VIRegister::YScale, 0x400);
	ScanoutOptions opts;
	opts.persist_frame_on_invalid_input = false;
	opts.blend_previous_frame = false;
	opts.vi.aa = false;
	opts.vi.scale = false;
	opts.vi.serrate = false;
	opts.vi.dither_filter = false;
	opts.vi.divot_filter = false;
	opts.vi.gamma_dither = false;
	std::vector<RGBA> colors;
	cp.scanout_sync(colors, width, height, opts);
	return colors;
}

// The colour image's upscaled samples, read back from the scanout.
struct Samples
{
	unsigned scale = 1;
	unsigned width = 0, height = 0;
	std::vector<RGBA> px;
	const RGBA &at(int x, int y) const { return px[size_t(y) * width + size_t(x)]; }
	bool drawn(int x, int y) const
	{
		const RGBA &p = at(x, y);
		return p.r || p.g || p.b;
	}
};

bool same(const RGBA &a, const RGBA &b)
{
	return a.r == b.r && a.g == b.g && a.b == b.b;
}

// FNV-1a over the samples' RGB.
uint64_t digest(const Samples &s)
{
	uint64_t h = 0xcbf29ce484222325ull;
	for (const RGBA &p : s.px)
		for (uint8_t byte : { p.r, p.g, p.b })
		{
			h ^= byte;
			h *= 0x100000001b3ull;
		}
	return h;
}

// Output column 2X + ox and row Y + oy show sample (X, Y); with every filter
// off both columns of a pair are equal. ox and oy scale with the image.
bool read_samples(CommandProcessor &cp, uint32_t fb_addr, unsigned scale, int ox1, int oy1, Samples &out)
{
	unsigned w = 0, h = 0;
	const std::vector<RGBA> colors = scan(cp, fb_addr, w, h);
	if (w != 640 * scale || h != 240 * scale || colors.size() != size_t(w) * h)
	{
		fail("scanout size " + std::to_string(w) + "x" + std::to_string(h) + " at " + std::to_string(scale) + "x");
		return false;
	}
	out.scale = scale;
	out.width = FB_WIDTH * scale;
	out.height = VIEW_ROWS * scale;
	out.px.assign(size_t(out.width) * out.height, RGBA{});
	const int ox = ox1 * int(scale), oy = oy1 * int(scale);
	unsigned pair_diffs = 0;
	for (unsigned y = 0; y < out.height; y++)
		for (unsigned x = 0; x < out.width; x++)
		{
			const int cx = 2 * int(x) + ox, cy = int(y) + oy;
			if (cx < 0 || cy < 0 || cx + 1 >= int(w) || cy >= int(h))
				continue;
			const RGBA &a = colors[size_t(cy) * w + size_t(cx)];
			const RGBA &b = colors[size_t(cy) * w + size_t(cx) + 1];
			pair_diffs += !same(a, b);
			out.px[size_t(y) * out.width + x] = a;
		}
	if (pair_diffs)
		fail("scanout column pairs differ at " + std::to_string(scale) + "x: the mapping is wrong");
	return true;
}

std::string where(const Case &c, unsigned scale, int x, int y)
{
	return std::string(c.name) + " " + std::to_string(scale) + "x (" + std::to_string(x) + ", " + std::to_string(y) + ")";
}

// Both ramps are linear, so a sample's red and green tell which point of the
// replacement it shows. The nx x ny native pixels from (x0, y0) show the
// texture's whole art, ds and dt native texels a pixel, a negative step from
// its far edge, in the given number of pieces on each axis with a rectangle
// each. The samples must go through every piece evenly from edge to edge. Only
// the clamp holds them back: taps stay on the texels the piece's native samples
// read, which on a minified one leave out the last texels.
void check_place(const std::string &name, const Samples &u, const Texture &tex, unsigned x0, unsigned y0, unsigned nx,
                 unsigned ny, double ds, double dt, unsigned pieces)
{
	const int k = int(u.scale);
	const double texels = &tex == &ATLAS ? ART_HI - ART_LO + 1 : tex.dim;
	const double piece = texels / pieces;
	// Half a texel of the mip level that the filter reads, in native texels: the first and the last tap.
	const double margin = 0.5 * std::max(1.0 / REPL_SCALE, std::max(std::abs(ds), std::abs(dt)) / k);
	// The replacement texel shown, a fraction between two of them where the filter blends.
	const auto position = [&](int i, double d) {
		const double step = std::abs(d), along = (i + 0.5) / k * step;
		const double first = std::floor(along / piece) * piece, last = first + piece - step + 1;
		const double at = std::min(std::max(along, first + margin), last - margin);
		return (d < 0 ? texels - at : at) * REPL_SCALE - 0.5;
	};
	unsigned placed = 0, misplaced = 0;
	for (int y = 0; y < k * int(ny); y++)
		for (int x = 0; x < k * int(nx); x++)
		{
			const double u_pos = position(x, ds), v_pos = position(y, dt);
			// ST has 5 fraction bits: 1/32 native texel is 0.9 steps of the ramp.
			const RGBA &p = u.at(k * int(x0) + x, k * int(y0) + y);
			const double red = 8 + 14 * u_pos, green = 8 + 14 * v_pos;
			const bool off = p.r < red - 2 || p.r > red + 2 || p.g < green - 2 || p.g > green + 2;
			if (off && !misplaced)
				fprintf(stderr, "%s %dx sample (%d, %d): shows %u, %u; the texel's point here is %.1f, %.1f\n", name.c_str(),
				        k, x, y, p.r, p.g, red, green);
			misplaced += off;
			placed++;
		}
	printf("%s %dx pack on: %u samples checked for their place, %u wrong\n", name.c_str(), k, placed, misplaced);
	if (misplaced)
		fail(name + " " + std::to_string(k) + "x pack on: " + std::to_string(misplaced) + " of " + std::to_string(placed) +
		     " samples show another point of the replacement");
}

// The clamp's properties on an upscaled replaced rectangle.
void check_replaced(const Case &c, const Samples &u)
{
	const int k = int(u.scale);
	unsigned drawn = 0, outside = 0, marker = 0, falls = 0;
	for (int y = 0; y < int(u.height); y++)
		for (int x = 0; x < int(u.width); x++)
		{
			if (!u.drawn(x, y))
				continue;
			drawn++;
			outside += x < k * int(c.x_first) || x >= k * int(c.x_last + 1) || y < k * int(c.y_first) ||
			           y >= k * int(c.y_last + 1);
			const RGBA &p = u.at(x, y);
			if (c.check == Check::NoMarker && p.b)
			{
				if (!marker)
					fprintf(stderr, "%s: marker filtered in (%02x%02x%02x)\n", where(c, u.scale, x, y).c_str(), p.r, p.g,
					        p.b);
				marker++;
			}
			if (c.check == Check::Rising)
			{
				const bool right = x + 1 < int(u.width) && u.drawn(x + 1, y);
				const bool below = y + 1 < int(u.height) && u.drawn(x, y + 1);
				const bool fell = (right && u.at(x + 1, y).r < p.r) || (below && u.at(x, y + 1).g < p.g);
				if (fell && !falls)
					fprintf(stderr, "%s: %02x%02x falls towards the next sample: the filter crossed the period's end\n",
					        where(c, u.scale, x, y).c_str(), p.r, p.g);
				falls += fell;
			}
		}
	// A magnified draw shows a blend with the next texel on its last pixel, as at 1x, so only steps of a texel
	// or more fill their pixels exactly.
	const int step = int16_t(c.dsdx);
	if (c.bilinear && (step >= ONE || -step >= ONE) && c.dtdy == ONE)
		check_place(c.name, u, *c.tex, c.x_first, c.y_first, c.x_last - c.x_first + 1, c.y_last - c.y_first + 1,
		            step / 1024.0, 1.0, 1);
	unsigned flat_rows = 0;
	if (c.detail && k > 1)
	{
		const int x0 = k * int(c.x_last);
		for (int y = k * int(c.y_first); y < k * int(c.y_last + 1); y++)
		{
			bool all_equal = true;
			for (int sx = 1; sx < k; sx++)
				all_equal = all_equal && same(u.at(x0 + sx, y), u.at(x0, y));
			flat_rows += all_equal;
		}
	}
	printf("%s %ux pack on: %u samples drawn, %u marker, %u falling, %u flat rows in the last native column\n", c.name,
	       u.scale, drawn, marker, falls, flat_rows);
	const std::string at = std::string(c.name) + " " + std::to_string(u.scale) + "x pack on: ";
	if (drawn - outside < unsigned(k * k) * (c.x_last - c.x_first + 1) * (c.y_last - c.y_first + 1))
		fail(at + "fewer samples drawn than the native pixels cover");
	if (outside)
		fail(at + std::to_string(outside) + " samples drawn outside the native pixels the 1x pass draws");
	if (marker)
		fail(at + std::to_string(marker) + " samples filtered a replacement texel outside the native footprint");
	if (falls)
		fail(at + std::to_string(falls) + " samples filtered across the wrap period's end");
	if (flat_rows)
		fail(at + std::to_string(flat_rows) + " rows of the last native column lost the replacement detail");
}

// Pinned on base e49c6d081 (before the clamp) with --print-digests: the pack-off
// images at 1x, 2x and 4x (snapped, so the clamp is not reached) and the
// pack-on images at 1x (the clamp acts only above 1x). Key: case, scale, pack.
const std::map<std::string, uint64_t> pinned = {
	{ "bilinear 1x off", 0x8249b9fc8247866dull },
	{ "bilinear 1x on", 0x8e6429b36fdce225ull },
	{ "bilinear 2-cycle 1x off", 0x8249b9fc8247866dull },
	{ "bilinear 2-cycle 1x on", 0x8e6429b36fdce225ull },
	{ "bilinear linear filter 1x off", 0x8249b9fc8247866dull },
	{ "bilinear linear filter 1x on", 0x8e6429b36fdce225ull },
	{ "point 1x off", 0x8249b9fc8247866dull },
	{ "point 1x on", 0x8e6429b36fdce225ull },
	{ "negative dsdx 1x off", 0x495ed21cdc579275ull },
	{ "negative dsdx 1x on", 0x6300fb4d0ef098a5ull },
	{ "minified 1x off", 0x57e91b9654c32165ull },
	{ "minified 1x on", 0x71983ec762ea4d06ull },
	{ "fractional edges 1x off", 0x91c0e1a0df09244dull },
	{ "fractional edges 1x on", 0xd7226e8a467faa25ull },
	{ "fractional edges point 1x off", 0x91c0e1a0df09244dull },
	{ "fractional edges point 1x on", 0x82886b4dfca07215ull },
	{ "fractional edges nearest 1x off", 0x91c0e1a0df09244dull },
	{ "fractional edges nearest 1x on", 0x2386c55961afd625ull },
	{ "wrap bilinear 1x off", 0x7670153ef61bb285ull },
	{ "wrap bilinear 1x on", 0x8e6429b36fdce225ull },
	{ "wrap point 1x off", 0x7670153ef61bb285ull },
	{ "wrap point 1x on", 0x8e6429b36fdce225ull },
	{ "wrap fractional edges 1x off", 0x2f9aa7dbd33deb35ull },
	{ "wrap fractional edges 1x on", 0x1850c4dc8521ec65ull },
	{ "bilinear 2x off", 0x30b6f51200eade05ull },
	{ "bilinear 2-cycle 2x off", 0x30b6f51200eade05ull },
	{ "bilinear linear filter 2x off", 0x30b6f51200eade05ull },
	{ "point 2x off", 0x30b6f51200eade05ull },
	{ "negative dsdx 2x off", 0xc2a63e40c103b1c5ull },
	{ "minified 2x off", 0xd80003292b77e435ull },
	{ "fractional edges 2x off", 0x94ed353b291c3585ull },
	{ "fractional edges point 2x off", 0x94ed353b291c3585ull },
	{ "fractional edges nearest 2x off", 0x94ed353b291c3585ull },
	{ "wrap bilinear 2x off", 0x8cfdda2fb2c0b665ull },
	{ "wrap point 2x off", 0x8cfdda2fb2c0b665ull },
	{ "wrap fractional edges 2x off", 0xf43e9b7eccd6c325ull },
	{ "bilinear 4x off", 0x5885128f3fe7b4a5ull },
	{ "bilinear 2-cycle 4x off", 0x5885128f3fe7b4a5ull },
	{ "bilinear linear filter 4x off", 0x5885128f3fe7b4a5ull },
	{ "point 4x off", 0x5885128f3fe7b4a5ull },
	{ "negative dsdx 4x off", 0x22bd9036603ed1a5ull },
	{ "minified 4x off", 0x2066f422e3e198e5ull },
	{ "fractional edges 4x off", 0x16500610fff4b725ull },
	{ "fractional edges point 4x off", 0x16500610fff4b725ull },
	{ "fractional edges nearest 4x off", 0x16500610fff4b725ull },
	{ "wrap bilinear 4x off", 0xcb69d2ba8e8b0425ull },
	{ "wrap point 4x off", 0xcb69d2ba8e8b0425ull },
	{ "wrap fractional edges 4x off", 0xb0a94a96c1527725ull },
};

std::string digest_key(const Case &c, unsigned scale, bool pack)
{
	return std::string(c.name) + " " + std::to_string(scale) + "x " + (pack ? "on" : "off");
}

struct Gpu
{
	Vulkan::Context context;
	Vulkan::Device device;
};

std::unique_ptr<Gpu> make_gpu()
{
	std::unique_ptr<Gpu> gpu(new Gpu);
	gpu->context.set_system_handles({});
	if (!gpu->context.init_instance_and_device(nullptr, 0, nullptr, 0))
		return nullptr;
	gpu->device.set_context(gpu->context);
	return gpu;
}
}

int main(int argc, char **argv)
{
	// --scales DIGITS (from 2, 4 and 8) runs only those factors after 1x; the
	// default is 24. --print-digests prints the pinned images' digests.
	std::string scales = "24";
	bool print_digests = false;
	for (int i = 1; i < argc; i++)
	{
		if (strcmp(argv[i], "--scales") == 0 && i + 1 < argc)
			scales = argv[++i];
		else if (strcmp(argv[i], "--print-digests") == 0)
			print_digests = true;
		else
		{
			fprintf(stderr, "usage: %s [--scales DIGITS] [--print-digests]\n", argv[0]);
			return 2;
		}
	}
	if (scales.empty() || scales.find_first_not_of("248") != std::string::npos)
	{
		fprintf(stderr, "--scales %s: give digits from 2, 4 and 8\n", scales.c_str());
		return 2;
	}

	const std::string icd = find_lavapipe_icd();
	if (icd.empty())
	{
		printf("SKIP: no lavapipe ICD (set VK_LAVAPIPE_ICD to override).\n");
		return 77;
	}
	// Only lavapipe: this test must never take a hardware GPU.
	setenv("VK_DRIVER_FILES", icd.c_str(), 1);
	setenv("VK_ICD_FILENAMES", icd.c_str(), 1);
	// Each pack-on draw is checked in the frame that first binds the
	// replacement, which only sync loading makes resident in time; the
	// player default (async) would show native until a later frame boundary.
	setenv("PARALLEL_RDP_HIRES_LOAD", "sync", 1);

	if (!Vulkan::Context::init_loader(nullptr))
	{
		printf("SKIP: no Vulkan loader.\n");
		return 77;
	}
	{
		const std::unique_ptr<Gpu> gpu = make_gpu();
		if (!gpu)
		{
			printf("SKIP: lavapipe device creation failed.\n");
			return 77;
		}
		printf("device %s\n", gpu->context.get_gpu_props().deviceName);
	}

	const char *tmp_root = getenv("TMPDIR");
	std::string dir_template = std::string(tmp_root && *tmp_root ? tmp_root : "/tmp") + "/emu-replaced-rect-XXXXXX";
	std::vector<char> dir_buf(dir_template.begin(), dir_template.end());
	dir_buf.push_back('\0');
	const char *dir = mkdtemp(dir_buf.data());
	if (!dir)
	{
		fail("mkdtemp");
		return 1;
	}

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(rdram, 0, RDRAM_SIZE);
	std::vector<std::string> packs;
	for (const Texture *tex : { &ATLAS, &WRAP })
	{
		for (unsigned t = 0; t < tex->dim; t++)
			for (unsigned s = 0; s < tex->dim; s++)
				write16(rdram, tex->addr + 2 * (t * tex->dim + s), native_texel(*tex, s, t));
		const unsigned rdim = tex->dim * REPL_SCALE;
		std::vector<uint8_t> rgba(4 * rdim * rdim);
		for (unsigned v = 0; v < rdim; v++)
			for (unsigned u = 0; u < rdim; u++)
				replacement_texel(*tex, u, v, &rgba[4 * (v * rdim + u)]);
		const uint32_t crc = rice_crc32_wrapped(rdram, RDRAM_SIZE, tex->addr, tex->dim, tex->dim,
		                                        uint32_t(TextureSize::Bpp16), tex->dim * 2);
		packs.push_back(std::string(dir) + "/" + tex->name + ".phrb");
		if (!write_pack(packs.back(), crc, tex->dim, rgba))
		{
			fail(std::string("writing the ") + tex->name + " pack");
			return 1;
		}
	}

	struct Run
	{
		unsigned scale;
		CommandProcessorFlags flags;
	};
	// An 8x renderer on lavapipe needs more than the default suite's 4 GB cap:
	// 8x runs alone, in the heavy tier.
	std::vector<Run> runs = { { 1, CommandProcessorFlags(0) } };
	if (scales.find('2') != std::string::npos)
		runs.push_back({ 2, COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT });
	if (scales.find('4') != std::string::npos)
		runs.push_back({ 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT });
	if (scales.find('8') != std::string::npos)
		runs.push_back({ 8, COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT });

	int ox1 = 0, oy1 = 0;
	unsigned digests_checked = 0;
	int status = 0;
	for (const Run &run : runs)
	{
		// A Vulkan device per factor: lavapipe keeps the pipelines of every
		// factor a device has used.
		const std::unique_ptr<Gpu> gpu = make_gpu();
		if (!gpu)
		{
			fail(std::to_string(run.scale) + "x: lavapipe device creation failed");
			break;
		}
		std::unique_ptr<CommandProcessor> cp(new CommandProcessor(gpu->device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, run.flags));
		if (!cp->device_is_supported())
		{
			printf("SKIP: lavapipe does not support the renderer.\n");
			status = 77;
			break;
		}
		for (size_t i = 0; i < std::size(cases); i++)
		{
			const Case &c = cases[i];
			for (bool pack : { false, true })
			{
				const uint32_t fb = 0x200000 + uint32_t(2 * i + pack) * FB_SPACING;
				memset(rdram + fb, 0, VIEW_ROWS * FB_WIDTH * 4);
				cp->set_hires_filter(c.hires_filter);
				cp->configure_hires_replacement(pack, pack ? packs : std::vector<std::string>{});
				if (pack && cp->get_hires_pack_status().state != HiresPackState::Loaded)
				{
					fail(std::string(c.name) + ": the packs did not load");
					continue;
				}
				const uint64_t placed = cp->get_hires_rule_counters().texrect_filtered_placements;
				draw(*cp, c, fb);
				if ((cp->get_hires_rule_counters().texrect_filtered_placements != placed) !=
				    (pack && c.bilinear && run.scale > 1))
					fail(digest_key(c, run.scale, pack) + ": the count of placed filtered rectangles is wrong");
				if (run.scale == 1 && i == 0 && !pack)
				{
					// The rectangle's top-left pixel is the first drawn output pixel.
					unsigned w = 0, h = 0;
					const std::vector<RGBA> colors = scan(*cp, fb, w, h);
					int first = -1;
					for (size_t p = 0; p < colors.size() && first < 0; p++)
						if (colors[p].r || colors[p].g || colors[p].b)
							first = int(p);
					if (first < 0 || w == 0)
					{
						fail("1x: the first rectangle is not in the scanout");
						break;
					}
					ox1 = first % int(w) - 2 * int(c.x_first);
					oy1 = first / int(w) - int(c.y_first);
					printf("1x mapping: column 2X%+d, row Y%+d\n", ox1, oy1);
				}
				Samples s;
				if (!read_samples(*cp, fb, run.scale, ox1, oy1, s))
					continue;
				// At 1x the presented pass draws replaced rectangles unclamped (the clamp
				// acts only above 1x), so only their pinned image is checked there.
				if (pack && run.scale > 1)
					check_replaced(c, s);
				if (run.scale == 8 || (pack && run.scale > 1))
					continue;
				const std::string key = digest_key(c, run.scale, pack);
				const uint64_t d = digest(s);
				if (print_digests)
				{
					printf("\t{ \"%s\", 0x%016llxull },\n", key.c_str(), (unsigned long long)d);
					continue;
				}
				const auto it = pinned.find(key);
				if (it == pinned.end())
					fail(key + ": no pinned digest");
				else if (it->second != d)
					fail(key + ": the image differs from the renderer before the clamp");
				else
					digests_checked++;
			}
		}
		for (size_t i = 0; i < std::size(joins) && run.scale > 1; i++)
		{
			const Join &j = joins[i];
			const uint32_t fb = 0x200000 + uint32_t(2 * std::size(cases) + i) * FB_SPACING;
			memset(rdram + fb, 0, VIEW_ROWS * FB_WIDTH * 4);
			cp->set_hires_filter(2);
			cp->configure_hires_replacement(true, packs);
			const uint64_t placed = cp->get_hires_rule_counters().texrect_filtered_placements;
			for (unsigned piece = 0; piece < 4; piece++)
				draw(*cp, join_piece(j, piece & 1, piece >> 1), fb);
			if (cp->get_hires_rule_counters().texrect_filtered_placements != placed + 4)
				fail(std::string(j.name) + ": not every piece counts as a placed filtered rectangle");
			Samples s;
			if (read_samples(*cp, fb, run.scale, ox1, oy1, s))
				check_place(j.name, s, ATLAS, JOIN_FIRST, JOIN_FIRST, 2 * join_pixels(j), 2 * join_pixels(j), j.step, j.step,
				            2);
		}
	}
	free(rdram);
	for (const std::string &pack : packs)
		unlink(pack.c_str());
	rmdir(dir);
	if (status)
		return status;
	if (failures)
	{
		fprintf(stderr, "%u failures\n", failures);
		return 1;
	}
	printf("replaced texture rectangle clamp on lavapipe: %zu cases, 1x and --scales %s, %u pinned images unchanged\n",
	       std::size(cases), scales.c_str(), digests_checked);
	return 0;
}
