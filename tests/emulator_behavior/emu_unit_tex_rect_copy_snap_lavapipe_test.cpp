// SPDX-License-Identifier: MIT
//
// Snapped texture rectangles (native-tex-rect enabled, the default; every
// Texture Rectangle Flip; and every copy-mode rectangle, which the option no
// longer unsnaps: ADR-0035 section 5, the narrowing) shown at 2x and 4x equal
// the 1x image scaled: every
// upscaled sample shows the texel of its native pixel, so the first pixel, the
// extent and the texel of each pixel are the native ones. Through the real
// renderer on lavapipe.
//
// The cases that matter are copy-mode rectangles with fractional top or left
// edges: the native pass draws the native pixel that contains the edge, and a
// snapped upscaled draw shades that pixel at its first sample, which lies
// before the edge. Anti-aliased 1- and 2-cycle rectangles are the same: any
// covered sample of a native pixel draws it, down to rectangles thinner than a
// pixel (stars, sparks). Without anti-aliasing the first sample decides, so
// those with the same edges are controls.
//
// Every texel of the 16x16 RGBA16 tile has its own colour (red 2s + 1, green
// 2t + 1), so each output sample names the texel it shows. Each case draws into
// its own 16-bit colour image, scanned out with every VI filter off.
//
// - 1x: RDRAM of every case is pinned (drawn box and a hash of the colour
//   image, recorded before the snapped copy fix), and the copy cases show the
//   texel (s0 + x - x0, t0 + y - y0) at every drawn pixel.
// - 2x and 4x: RDRAM equals the 1x RDRAM, and every sample equals its native
//   pixel at 1x.
// - 2x and 4x with native-tex-rect disabled: the same for the copy-mode and
//   flip cases, which are snapped regardless of the option. Before the
//   narrowing the option unsnapped copy-mode rectangles too, and the copy
//   cases did not equal 1x scaled there. The 1- and 2-cycle cases are
//   unsnapped by the option and are not checked there.
//
// 8x is not run: an 8x renderer on lavapipe needs more than the 4 GB the unit
// suite runs under. Exit 77 (skip) when no lavapipe ICD is installed. The test
// never selects a hardware driver.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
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

uint16_t read16(const uint8_t *rdram, uint32_t addr)
{
	uint16_t value;
	memcpy(&value, rdram + (addr ^ 2u), sizeof(value));
	return value;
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

enum class Cycle
{
	Copy,
	One,
	Two,
	OneAA,
	TwoAA
};

// The colour image a case draws, as RDRAM holds it at 1x: the box of non-zero
// halfwords (inclusive) and an FNV-1a hash of the whole image.
struct Pinned
{
	int x0, y0, x1, y1;
	uint64_t hash;
};

struct Case
{
	const char *name;
	Cycle cycle;
	bool flip;
	unsigned xh, yh, xl, yl; // quarter pixels (u10.2)
	unsigned s0, t0;         // s10.5
	unsigned dsdx, dtdy;     // s5.10
	unsigned scissor_xh, scissor_yh; // quarter pixels; the scissor's other corner is the image's
	Pinned at_1x;
};

// Copy mode steps S by 4 texels per 4 pixels (dS/dx 4.0) and T by one texel per row.
// 1- and 2-cycle rectangles step S by one texel per pixel.
constexpr unsigned S2 = 2 << 5, T2 = 2 << 5, T2_5 = (2 << 5) | 16;
const Case cases[] = {
	{ "copy, integer edges", Cycle::Copy, false, 32, 32, 60, 60, S2, T2, 0x1000, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0xbe7a4eb1860315a5ull } },
	{ "copy, edges at .25", Cycle::Copy, false, 33, 33, 61, 61, S2, T2, 0x1000, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0xbe7a4eb1860315a5ull } },
	{ "copy, edges at .5", Cycle::Copy, false, 34, 34, 62, 62, S2, T2, 0x1000, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0xbe7a4eb1860315a5ull } },
	{ "copy, edges at .75", Cycle::Copy, false, 35, 35, 63, 63, S2, T2, 0x1000, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0xbe7a4eb1860315a5ull } },
	{ "copy, left .75, right .25", Cycle::Copy, false, 35, 33, 57, 61, S2, T2, 0x1000, 0x400, 0, 0,
	  { 8, 8, 14, 15, 0x4545f8a854299abdull } },
	{ "copy, top .25, T origin 2.5", Cycle::Copy, false, 32, 33, 60, 61, S2, T2_5, 0x1000, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0xbe7a4eb1860315a5ull } },
	{ "copy, scissor at 8.5", Cycle::Copy, false, 32, 32, 60, 60, S2, T2, 0x1000, 0x400, 34, 34,
	  { 8, 8, 15, 15, 0xbe7a4eb1860315a5ull } },
	{ "copy flip, edges at .25", Cycle::Copy, true, 33, 33, 61, 61, S2, T2, 0x400, 0x1000, 0, 0,
	  { 8, 8, 15, 15, 0x9a837efa32bead65ull } },
	{ "1-cycle, edges at .25", Cycle::One, false, 33, 33, 61, 61, S2, T2, 0x400, 0x400, 0, 0,
	  { 9, 9, 15, 15, 0xee726c9a817f66a8ull } },
	{ "1-cycle, edges at .75", Cycle::One, false, 35, 35, 63, 63, S2, T2, 0x400, 0x400, 0, 0,
	  { 9, 9, 15, 15, 0x043b65f899e9ab47ull } },
	{ "2-cycle, edges at .25", Cycle::Two, false, 33, 33, 61, 61, S2, T2, 0x400, 0x400, 0, 0,
	  { 9, 9, 15, 15, 0xee726c9a817f66a8ull } },
	{ "1-cycle AA, edges at .25", Cycle::OneAA, false, 33, 33, 61, 61, S2, T2, 0x400, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0x015d6a9d3a6d83f2ull } },
	{ "1-cycle AA, edges at .5", Cycle::OneAA, false, 34, 34, 62, 62, S2, T2, 0x400, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0xcec8a39122654c39ull } },
	{ "1-cycle AA, edges at .75", Cycle::OneAA, false, 35, 35, 63, 63, S2, T2, 0x400, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0xb9b2f88efe0d59deull } },
	{ "2-cycle AA, edges at .5", Cycle::TwoAA, false, 34, 34, 62, 62, S2, T2, 0x400, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0xcec8a39122654c39ull } },
	{ "1-cycle AA, half a pixel inside one", Cycle::OneAA, false, 33, 33, 35, 35, S2, T2, 0x400, 0x400, 0, 0,
	  { 8, 8, 8, 8, 0xfe7607aa90bd643cull } },
	{ "1-cycle AA, half a pixel across two", Cycle::OneAA, false, 35, 33, 37, 37, S2, T2, 0x400, 0x400, 0, 0,
	  { 8, 8, 9, 9, 0x13b05a70843fefbcull } },
	{ "1-cycle AA, scissor at 8.5", Cycle::OneAA, false, 32, 32, 60, 60, S2, T2, 0x400, 0x400, 34, 34,
	  { 8, 8, 14, 14, 0x4590376a8528bb45ull } },
	{ "1-cycle AA flip, edges at .5", Cycle::OneAA, true, 34, 34, 62, 62, S2, T2, 0x400, 0x400, 0, 0,
	  { 8, 8, 15, 15, 0x88610bcf5087f445ull } },
	{ "1-cycle flip, edges at .5", Cycle::One, true, 34, 34, 62, 62, S2, T2, 0x400, 0x400, 0, 0,
	  { 9, 9, 15, 15, 0xe342ef472c564469ull } },
};

void draw(CommandProcessor &cp, const Case &c, uint32_t fb_addr)
{
	const uint32_t rgba = 0, b16 = 2;
	const uint32_t line = TEX_DIM * 2 / 8;
	const uint32_t hi = (TEX_DIM - 1) << 2;
	enqueue(cp, { (0x3fu << 24) | (rgba << 21) | (b16 << 19) | (FB_WIDTH - 1), fb_addr });             // SetColorImage
	enqueue(cp, { (0x2du << 24) | (c.scissor_xh << 12) | c.scissor_yh,
	              (FB_WIDTH << 14) | (FB_HEIGHT << 2) });                                                // SetScissor
	if (c.cycle == Cycle::Copy)
	{
		enqueue(cp, { (0x2fu << 24) | (2u << 20), 0 });                                                 // SetOtherModes: copy
	}
	else
	{
		// SetOtherModes: 1- or 2-cycle, point sampled, bi_lerp 0/1, no dither; the blender passes the pixel through.
		const bool two = c.cycle == Cycle::Two || c.cycle == Cycle::TwoAA;
		const bool aa = c.cycle == Cycle::OneAA || c.cycle == Cycle::TwoAA;
		enqueue(cp, { (0x2fu << 24) | (two ? 1u << 20 : 0u) | (1u << 11) | (1u << 10) |
		              (3u << 6) | (3u << 4), aa ? 1u << 3 : 0u });
		// SetCombine: colour and alpha = TEXEL0 in both cycles (in the second cycle that is the texel of tile + 1).
		enqueue(cp, { (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (15u << 5) | 31u,
		              (15u << 28) | (15u << 24) | (7u << 21) | (7u << 18) | (1u << 15) | (7u << 12) | (1u << 9) |
		              (1u << 6) | (7u << 3) | 1u });
	}
	enqueue(cp, { (0x3du << 24) | (rgba << 21) | (b16 << 19) | (TEX_DIM - 1), TEXTURE_ADDR });          // SetTextureImage
	enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), 7u << 24 });                 // SetTile 7
	enqueue(cp, { 0x31u << 24, 0 });                                                                     // SyncLoad
	enqueue(cp, { 0x34u << 24, (7u << 24) | (hi << 12) | hi });                                          // LoadTile 7
	enqueue(cp, { 0x27u << 24, 0 });                                                                     // SyncPipe
	// Tiles 0 and 1: the same texels, wrapping with a 16-texel period on both axes.
	const uint32_t wrap = (4u << 14) | (4u << 4);
	for (uint32_t tile : { 0u, 1u })
	{
		enqueue(cp, { (0x35u << 24) | (rgba << 21) | (b16 << 19) | (line << 9), (tile << 24) | wrap });   // SetTile
		enqueue(cp, { 0x32u << 24, (tile << 24) | (hi << 12) | hi });                                    // SetTileSize
	}
	enqueue(cp, { 0x28u << 24, 0 });                                                                     // SyncTile
	enqueue(cp, { ((c.flip ? 0x25u : 0x24u) << 24) | (c.xl << 12) | c.yl, (c.xh << 12) | c.yh,
	              (c.s0 << 16) | c.t0, (c.dsdx << 16) | c.dtdy });                                       // TextureRectangle(Flip)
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

std::string texel_name(const Texel &t)
{
	return t.drawn() ? "texel " + std::to_string(t.s) + "," + std::to_string(t.t) : std::string("nothing");
}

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

// The colour image as RDRAM holds it after a case.
struct Image
{
	std::vector<uint16_t> halfwords;
	Pinned pinned = { -1, -1, -1, -1, 0 };
};

Image read_image(const uint8_t *rdram, uint32_t fb_addr)
{
	Image img;
	img.halfwords.resize(FB_WIDTH * FB_HEIGHT);
	uint64_t hash = 0xcbf29ce484222325ull;
	int x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1;
	for (unsigned i = 0; i < FB_WIDTH * FB_HEIGHT; i++)
	{
		const uint16_t v = read16(rdram, fb_addr + 2 * i);
		img.halfwords[i] = v;
		for (uint8_t byte : { uint8_t(v >> 8), uint8_t(v) })
			hash = (hash ^ byte) * 0x100000001b3ull;
		if (v)
		{
			const int x = int(i % FB_WIDTH), y = int(i / FB_WIDTH);
			x0 = std::min(x0, x);
			y0 = std::min(y0, y);
			x1 = std::max(x1, x);
			y1 = std::max(y1, y);
		}
	}
	if (x1 >= 0)
		img.pinned = { x0, y0, x1, y1, hash };
	else
		img.pinned.hash = hash;
	return img;
}

std::string pinned_name(const Pinned &p)
{
	char buf[96];
	snprintf(buf, sizeof(buf), "box (%d,%d)-(%d,%d) hash 0x%016" PRIx64, p.x0, p.y0, p.x1, p.y1, p.hash);
	return buf;
}

// 1x copy cases without flip: every pixel of the box shows texel
// (s0 + x - x0, t0 + y - y0) mod 16, as its exact texel colour; nothing outside.
void check_copy_mapping_1x(const Case &c, const Image &img, const std::string &where)
{
	const Pinned &b = img.pinned;
	const unsigned s_first = (c.s0 >> 5) & (TEX_DIM - 1), t_first = (c.t0 >> 5) & (TEX_DIM - 1);
	unsigned wrong = 0;
	for (unsigned y = 0; y < FB_HEIGHT; y++)
		for (unsigned x = 0; x < FB_WIDTH; x++)
		{
			const bool inside = int(x) >= b.x0 && int(x) <= b.x1 && int(y) >= b.y0 && int(y) <= b.y1;
			const uint16_t want = inside ? texel_color((s_first + x - b.x0) % TEX_DIM, (t_first + y - b.y0) % TEX_DIM) : 0;
			wrong += img.halfwords[y * FB_WIDTH + x] != want;
		}
	if (wrong)
		fail(where + ": " + std::to_string(wrong) + " halfwords differ from the copy mapping from texel " +
		     std::to_string(s_first) + "," + std::to_string(t_first));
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

// The cases a run draws snapped: all of them with the option enabled, else
// the copy-mode and flip ones.
bool snapped(const Case &c, const Run &run)
{
	return run.native_tex_rect || c.flip || c.cycle == Cycle::Copy;
}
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
		{ 1, CommandProcessorFlags(0), true },
		{ 2, COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT, true },
		{ 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT, true },
		{ 2, COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT, false },
		{ 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT, false },
	};

	int ox1 = 0, oy1 = 0;
	std::vector<Samples> native(std::size(cases));
	std::vector<Image> native_rdram(std::size(cases));
	int status = 0;
	for (const Run &run : runs)
	{
		const std::string label = std::to_string(run.scale) + "x" + (run.native_tex_rect ? "" : " option disabled");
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
			if (!snapped(c, run))
				continue;
			const std::string where = std::string(c.name) + " " + label;
			const uint32_t fb = FB_BASE + uint32_t(i) * FB_STRIDE;
			memset(rdram + fb, 0, FB_BYTES);
			draw(*cp, c, fb);
			Image img = read_image(rdram, fb);

			if (run.scale == 1 && i == 0)
			{
				// The first case covers pixel (8, 8) first: find where the scanout shows it.
				unsigned w = 0, h = 0;
				const std::vector<RGBA> colors = scan(*cp, fb, w, h);
				int first = -1;
				for (size_t p = 0; p < colors.size() && first < 0; p++)
					if (colors[p].r || colors[p].g || colors[p].b)
						first = int(p);
				if (first < 0 || w == 0 || img.pinned.x0 != 8 || img.pinned.y0 != 8)
				{
					fprintf(stderr, "FAIL: 1x: the first rectangle does not start at pixel (8, 8) in RDRAM and the scanout\n");
					free(rdram);
					return 1;
				}
				ox1 = first % int(w) - 16;
				oy1 = first / int(w) - 8;
			}

			Samples s;
			if (!read_samples(*cp, fb, run.scale, ox1, oy1, s, where))
				continue;

			if (run.scale == 1)
			{
				printf("%s: %s\n", where.c_str(), pinned_name(img.pinned).c_str());
				const Pinned &p = img.pinned, &want = c.at_1x;
				if (p.x0 != want.x0 || p.y0 != want.y0 || p.x1 != want.x1 || p.y1 != want.y1 || p.hash != want.hash)
					fail(where + ": RDRAM is " + pinned_name(p) + ", pinned " + pinned_name(want));
				if (c.cycle == Cycle::Copy && !c.flip)
					check_copy_mapping_1x(c, img, where);
				native[i] = std::move(s);
				native_rdram[i] = std::move(img);
				continue;
			}

			// The native pass writes RDRAM at every factor.
			if (img.halfwords != native_rdram[i].halfwords)
				fail(where + ": RDRAM differs from 1x (" + pinned_name(img.pinned) + ")");

			// Every sample equals the 1x pixel of its native pixel.
			unsigned differ = 0;
			std::string first;
			for (unsigned y = 0; y < s.height; y++)
				for (unsigned x = 0; x < s.width; x++)
				{
					const Texel &want = native[i].at(x / run.scale, y / run.scale);
					if (s.at(x, y) == want)
						continue;
					if (!differ)
						first = " (first at sample " + std::to_string(x) + "," + std::to_string(y) + ": " +
						        texel_name(s.at(x, y)) + ", 1x pixel " + std::to_string(x / run.scale) + "," +
						        std::to_string(y / run.scale) + " shows " + texel_name(want) + ")";
					differ++;
				}
			printf("%s: %u samples differ from their 1x pixel\n", where.c_str(), differ);
			if (differ)
				fail(where + ": " + std::to_string(differ) + " samples differ from their 1x pixel" + first);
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
	printf("snapped texture rectangles at 2x and 4x equal 1x scaled for %zu cases\n", std::size(cases));
	return 0;
}
