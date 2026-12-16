// SPDX-License-Identifier: MIT
//
// Copy-mode texture rectangles at upscale, through the real renderer on
// lavapipe. Copy mode does not filter, so the edge clamp does not reach it;
// a neighbouring texel can only appear where an upscaled sample steps to a
// texel no native pixel of the rectangle shows.
//
// Every texel of the 16x16 RGBA16 tile has its own colour (red 2s + 1, green
// 2t + 1), so each output sample names the texel it shows. Each case draws a
// copy-mode rectangle with fractional edges or a fractional S or T origin into
// its own 16-bit colour image, scanned out with every VI filter off.
//
// - 1x: the T each native row shows, and the rectangle's texel range.
// - 2x and 4x unsnapped (native texture rectangles off): every drawn sample
//   shows a texel inside the 1x range, and the T of its native row at 1x.
//   Copy mode takes S at the native pixel and T at the native line; with a
//   fractional T origin, T at the upscaled row would show the next texel row
//   in the lower rows of each line, past the range in the last one.
// - 4x snapped (native texture rectangles on, the default): the image is
//   pinned by a digest per case, and the integer-edge case equals 1x pixel for
//   pixel. Snapped rectangles take their span edges and first S from the
//   native line, so they draw 1x scaled (emu.unit.tex_rect_copy_snap_lavapipe
//   checks that equality).
//
// Exit 77 (skip) when no lavapipe ICD is installed. The test never selects a
// hardware driver.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace RDP;

namespace
{
constexpr size_t RDRAM_SIZE = 8 * 1024 * 1024;
constexpr uint32_t TEXTURE_ADDR = 0x100000;
constexpr unsigned TEX_DIM = 16;
constexpr unsigned FB_WIDTH = 320;
constexpr unsigned FB_HEIGHT = 240;
constexpr uint32_t FB_BYTES = FB_WIDTH * FB_HEIGHT * 2;
constexpr uint32_t FB_BASE = 0x200000;
constexpr uint32_t FB_STRIDE = (FB_BYTES + 0xffff) & ~0xffffu;

unsigned failures;

void fail(const std::string &message)
{
	fprintf(stderr, "FAIL: %s\n", message.c_str());
	failures++;
}

// Texel (s, t): red 2s + 1, green 2t + 1, blue 0, alpha 1. Never black.
uint16_t texel_color(unsigned s, unsigned t)
{
	return uint16_t(((2 * s + 1) << 11) | ((2 * t + 1) << 6) | 1u);
}

// RDRAM holds big-endian halfwords in host-order 32-bit words.
void write16(uint8_t *rdram, uint32_t addr, uint16_t value)
{
	memcpy(rdram + (addr ^ 2u), &value, sizeof(value));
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

constexpr unsigned HALF = 16, QUARTER = 8; // of a texel, in s10.5

struct Case
{
	const char *name;
	unsigned xh, yh, xl, yl; // quarter pixels (u10.2)
	unsigned s0, t0;         // s10.5
	// digest() of the 4x snapped image.
	uint64_t snapped_digest;
};

// Copy mode steps S by 4 texels per 4 pixels (dS/dx 4.0) and T by one texel per row.
const Case cases[] = {
	{ "integer edges", 32, 32, 60, 60, 2 << 5, 2 << 5, 0xf5ad3711ef4045a5ull },
	{ "edges at .25", 33, 33, 61, 61, 2 << 5, 2 << 5, 0xf5ad3711ef4045a5ull },
	{ "edges at .5", 34, 34, 62, 62, 2 << 5, 2 << 5, 0xf5ad3711ef4045a5ull },
	{ "edges at .75", 35, 35, 63, 63, 2 << 5, 2 << 5, 0xf5ad3711ef4045a5ull },
	{ "left .75, right .25", 35, 33, 57, 61, 2 << 5, 2 << 5, 0x8f78d418c8e86c65ull },
	{ "left .25, right whole", 33, 33, 60, 60, 2 << 5, 2 << 5, 0xf5ad3711ef4045a5ull },
	{ "T origin 2.5, top .25", 32, 33, 60, 61, 2 << 5, (2 << 5) | HALF, 0xf5ad3711ef4045a5ull },
	{ "S origin 2.5, left .25", 33, 32, 61, 60, (2 << 5) | HALF, 2 << 5, 0xf5ad3711ef4045a5ull },
	{ "S and T origins 2.75, edges at .5", 34, 34, 62, 62, (2 << 5) | HALF | QUARTER, (2 << 5) | HALF | QUARTER,
	  0xf5ad3711ef4045a5ull },
};

void draw(CommandProcessor &cp, const Case &c, uint32_t fb_addr)
{
	const uint32_t rgba = 0, b16 = 2;
	const uint32_t line = TEX_DIM * 2 / 8;
	const uint32_t hi = (TEX_DIM - 1) << 2;
	enqueue(cp, { (0x3fu << 24) | (rgba << 21) | (b16 << 19) | (FB_WIDTH - 1), fb_addr });             // SetColorImage
	enqueue(cp, { (0x2du << 24), (FB_WIDTH << 14) | (FB_HEIGHT << 2) });                               // SetScissor
	enqueue(cp, { (0x2fu << 24) | (2u << 20), 0 });                                                     // SetOtherModes: copy
	enqueue(cp, { (0x3du << 24) | (rgba << 21) | (b16 << 19) | (TEX_DIM - 1), TEXTURE_ADDR });          // SetTextureImage
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), 7u << 24 });                 // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                                                     // SyncLoad
	enqueue(cp, { 0x34u << 24, (7u << 24) | (hi << 12) | hi });                                          // LoadTile 7
	enqueue(cp, { 0x27u << 24, 0 });                                                                     // SyncPipe
	// Tile 0: the same texels, wrapping with a 16-texel period on both axes.
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), (4u << 14) | (4u << 4) });   // SetTile 0
	enqueue(cp, { 0x32u << 24, (hi << 12) | hi });                                                       // SetTileSize 0
	enqueue(cp, { 0x28u << 24, 0 });                                                                     // SyncTile
	enqueue(cp, { (0x24u << 24) | (c.xl << 12) | c.yl, (c.xh << 12) | c.yh, (c.s0 << 16) | c.t0,
	              (0x1000u << 16) | 0x400u });                                                           // TextureRectangle
	enqueue(cp, { 0x29u << 24, 0 });                                                                     // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// The scanout of the 16-bit colour image at fb_addr: NTSC 320x240 timing,
// every VI filter off. Each colour-image sample appears in two output columns.
std::vector<RGBA> scan(CommandProcessor &cp, uint32_t fb_addr, unsigned &width, unsigned &height)
{
	cp.set_vi_register(VIRegister::Control, VI_CONTROL_TYPE_RGBA5551_BIT | VI_CONTROL_AA_MODE_RESAMP_REPLICATE_BIT);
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

// A sample's texel, or (-1, -1) where nothing is drawn.
struct Texel
{
	int s = -1, t = -1;
	bool drawn() const { return s >= 0; }
	bool operator==(const Texel &o) const { return s == o.s && t == o.t; }
};

struct Samples
{
	unsigned width = 0, height = 0;
	std::vector<Texel> px;
	const Texel &at(unsigned x, unsigned y) const { return px[size_t(y) * width + x]; }
};

// Output column 2X + ox and row Y + oy show sample (X, Y); ox and oy scale with the image.
bool read_samples(CommandProcessor &cp, uint32_t fb_addr, unsigned scale, int ox1, int oy1, Samples &out,
                  const std::string &where)
{
	unsigned w = 0, h = 0;
	const std::vector<RGBA> colors = scan(cp, fb_addr, w, h);
	if (w != 640 * scale || h != 240 * scale || colors.size() != size_t(w) * h)
	{
		fail(where + ": scanout size " + std::to_string(w) + "x" + std::to_string(h));
		return false;
	}
	out.width = FB_WIDTH * scale;
	out.height = FB_HEIGHT * scale;
	out.px.assign(size_t(out.width) * out.height, Texel{});
	const int ox = ox1 * int(scale), oy = oy1 * int(scale);
	unsigned bad = 0;
	for (unsigned y = 0; y < out.height; y++)
		for (unsigned x = 0; x < out.width; x++)
		{
			const int cx = 2 * int(x) + ox, cy = int(y) + oy;
			if (cx < 0 || cy < 0 || cx + 1 >= int(w) || cy >= int(h))
				continue;
			const RGBA &a = colors[size_t(cy) * w + size_t(cx)];
			const RGBA &b = colors[size_t(cy) * w + size_t(cx) + 1];
			if (a.r != b.r || a.g != b.g || a.b != b.b)
				bad++;
			const unsigned r5 = a.r >> 3, g5 = a.g >> 3, b5 = a.b >> 3;
			if (!r5 && !g5 && !b5)
				continue;
			if (!(r5 & 1) || !(g5 & 1) || b5)
				bad++;
			out.px[size_t(y) * out.width + x] = Texel{ int(r5 >> 1), int(g5 >> 1) };
		}
	if (bad)
		fail(where + ": " + std::to_string(bad) + " samples are not a texel colour or column pairs differ");
	return true;
}

// What the 1x image shows: the texel range and the T of each native row.
struct Native
{
	int s_lo = 1 << 30, s_hi = -1, t_lo = 1 << 30, t_hi = -1;
	unsigned drawn = 0;
	std::map<unsigned, int> row_t;
	bool rows_uniform = true;
};

Native native_of(const Samples &s)
{
	Native n;
	for (unsigned y = 0; y < s.height; y++)
		for (unsigned x = 0; x < s.width; x++)
		{
			const Texel &t = s.at(x, y);
			if (!t.drawn())
				continue;
			n.s_lo = std::min(n.s_lo, t.s);
			n.s_hi = std::max(n.s_hi, t.s);
			n.t_lo = std::min(n.t_lo, t.t);
			n.t_hi = std::max(n.t_hi, t.t);
			n.drawn++;
			auto it = n.row_t.find(y);
			if (it == n.row_t.end())
				n.row_t[y] = t.t;
			else if (it->second != t.t)
				n.rows_uniform = false;
		}
	return n;
}

// FNV-1a over every sample's texel, undrawn samples included.
uint64_t digest(const Samples &s)
{
	uint64_t h = 0xcbf29ce484222325ull;
	for (const Texel &t : s.px)
		for (int v : { t.s, t.t })
		{
			h ^= uint64_t(uint8_t(v));
			h *= 0x100000001b3ull;
		}
	return h;
}

// Unsnapped: every drawn sample inside the 1x texel range, on its native row's T.
void check_unsnapped(const std::string &where, const Samples &s, const Native &n, unsigned scale)
{
	unsigned drawn = 0, outside = 0, off_row = 0;
	std::string first_outside, first_off_row;
	for (unsigned y = 0; y < s.height; y++)
		for (unsigned x = 0; x < s.width; x++)
		{
			const Texel &t = s.at(x, y);
			if (!t.drawn())
				continue;
			drawn++;
			const bool out_of_range = t.s < n.s_lo || t.s > n.s_hi || t.t < n.t_lo || t.t > n.t_hi;
			auto row = n.row_t.find(y / scale);
			const bool wrong_row = row != n.row_t.end() && row->second != t.t;
			if (!out_of_range && !wrong_row)
				continue;
			const std::string at = " (first at sample " + std::to_string(x) + "," + std::to_string(y) + ": texel " +
			                       std::to_string(t.s) + "," + std::to_string(t.t) + ")";
			if (out_of_range && !outside++)
				first_outside = at;
			if (wrong_row && !off_row++)
				first_off_row = at;
		}
	printf("%s: %u samples drawn, %u outside S %d..%d T %d..%d, %u off their native row's T\n", where.c_str(), drawn,
	       outside, n.s_lo, n.s_hi, n.t_lo, n.t_hi, off_row);
	if (!drawn)
		fail(where + ": nothing drawn");
	if (outside)
		fail(where + ": " + std::to_string(outside) + " samples show a texel outside the rectangle's 1x texel range" +
		     first_outside);
	if (off_row)
		fail(where + ": " + std::to_string(off_row) + " samples show a T other than their native row's at 1x" +
		     first_off_row);
}

// A Vulkan device per run: lavapipe keeps the compiled pipelines of every
// factor a device has used, so a shared device holds them all at once.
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

struct Run
{
	unsigned scale;
	CommandProcessorFlags flags;
	bool native_tex_rect;
};
}

int main()
{
	const std::string icd = find_lavapipe_icd();
	if (icd.empty())
	{
		printf("SKIP: no lavapipe ICD (set VK_LAVAPIPE_ICD to override).\n");
		return 77;
	}
	// Only lavapipe: this test must never take a hardware GPU.
	setenv("VK_DRIVER_FILES", icd.c_str(), 1);
	setenv("VK_ICD_FILENAMES", icd.c_str(), 1);
	if (!Vulkan::Context::init_loader(nullptr))
	{
		printf("SKIP: no Vulkan loader.\n");
		return 77;
	}

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(rdram, 0, RDRAM_SIZE);
	for (unsigned t = 0; t < TEX_DIM; t++)
		for (unsigned s = 0; s < TEX_DIM; s++)
			write16(rdram, TEXTURE_ADDR + 2 * (t * TEX_DIM + s), texel_color(s, t));

	const Run runs[] = {
		{ 1, CommandProcessorFlags(0), false },
		{ 2, COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT, false },
		{ 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT, false },
		{ 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT, true },
	};

	int ox1 = 0, oy1 = 0;
	std::vector<Samples> native_samples(std::size(cases));
	std::vector<Native> natives(std::size(cases));
	int status = 0;
	for (const Run &run : runs)
	{
		const std::string label = std::to_string(run.scale) + "x" + (run.native_tex_rect ? " snapped" : "");
		const std::unique_ptr<Gpu> gpu = make_gpu();
		if (!gpu)
		{
			if (run.scale == 1)
			{
				printf("SKIP: lavapipe device creation failed.\n");
				status = 77;
				break;
			}
			fail(label + ": lavapipe device creation failed");
			break;
		}
		std::unique_ptr<CommandProcessor> cp(new CommandProcessor(gpu->device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, run.flags));
		if (!cp->device_is_supported())
		{
			printf("SKIP: lavapipe does not support the renderer.\n");
			status = 77;
			break;
		}
		Quirks quirks;
		quirks.set_native_resolution_tex_rect(run.native_tex_rect);
		cp->set_quirks(quirks);
		for (size_t i = 0; i < std::size(cases); i++)
		{
			const Case &c = cases[i];
			const std::string where = std::string(c.name) + " " + label;
			const uint32_t fb = FB_BASE + uint32_t(i) * FB_STRIDE;
			memset(rdram + fb, 0, FB_BYTES);
			draw(*cp, c, fb);
			if (run.scale == 1 && i == 0)
			{
				// The first case covers pixel (8, 8) first: find where the scanout shows it.
				unsigned w = 0, h = 0;
				const std::vector<RGBA> colors = scan(*cp, fb, w, h);
				int first = -1;
				for (size_t p = 0; p < colors.size() && first < 0; p++)
					if (colors[p].r || colors[p].g || colors[p].b)
						first = int(p);
				if (first < 0 || w == 0)
				{
					fprintf(stderr, "FAIL: 1x: the first rectangle is not in the scanout\n");
					free(rdram);
					return 1;
				}
				ox1 = first % int(w) - 16;
				oy1 = first / int(w) - 8;
				printf("1x mapping: column 2X%+d, row Y%+d\n", ox1, oy1);
			}
			Samples s;
			if (!read_samples(*cp, fb, run.scale, ox1, oy1, s, where))
				continue;
			if (run.scale == 1)
			{
				natives[i] = native_of(s);
				const Native &n = natives[i];
				printf("%s: %u pixels, texels S %d..%d, T %d..%d\n", where.c_str(), n.drawn, n.s_lo, n.s_hi, n.t_lo,
				       n.t_hi);
				if (!n.drawn)
					fail(where + ": nothing drawn");
				if (!n.rows_uniform)
					fail(where + ": a native row shows more than one T");
				native_samples[i] = std::move(s);
				continue;
			}
			if (run.native_tex_rect)
			{
				// The default path must not move: its image is pinned per case.
				const uint64_t d = digest(s);
				printf("%s: digest 0x%016" PRIx64 "\n", where.c_str(), d);
				if (d != c.snapped_digest)
				{
					char buf[96];
					snprintf(buf, sizeof(buf), ": digest 0x%016" PRIx64 ", pinned 0x%016" PRIx64, d, c.snapped_digest);
					fail(where + buf);
				}
				if (i == 0)
				{
					// Integer edges: every sample equals its 1x pixel, which checks the mapping.
					unsigned differ = 0;
					for (unsigned y = 0; y < s.height; y++)
						for (unsigned x = 0; x < s.width; x++)
							differ += !(s.at(x, y) == native_samples[i].at(x / run.scale, y / run.scale));
					if (differ)
						fail(where + ": " + std::to_string(differ) + " samples differ from the 1x pixel");
				}
				continue;
			}
			check_unsnapped(where, s, natives[i], run.scale);
		}
	}

	free(rdram);
	if (status)
		return status;
	if (failures)
	{
		fprintf(stderr, "%u failures\n", failures);
		return 1;
	}
	printf("copy-mode rectangles: %zu cases inside their texel range on their native rows' T at 2x and 4x, "
	       "the snapped path unchanged\n",
	       std::size(cases));
	return 0;
}
