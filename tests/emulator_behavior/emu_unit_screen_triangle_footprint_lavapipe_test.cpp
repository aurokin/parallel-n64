// SPDX-License-Identifier: MIT
//
// Bars and panels drawn as two flat, opaque triangles above 1x
// (rdp_screen_triangle_policy.hpp): their right and bottom edges reach the end
// of their native pixel, as at 1x, so the shape meets the snapped rectangles
// and pictures beside it. Through the real renderer on lavapipe.
//
// - A selected bar covers exactly the samples from its own left and top edge to
//   the end of the native pixels of its right and bottom edge.
// - A half drawn alone (the head of an arrow, a needle) fills the native pixels
//   of its right column and bottom row that the console draws, and is otherwise
//   the triangle that the upscaled pass draws without the rule.
// - Controls end at their own four edges: the same bar with anti-aliasing,
//   blended with the picture, with a shade that changes, with a texture, and
//   bars too thin for the console to draw.
// - A bar that shares its fractional left or top edge with a triangle that is
//   not selected leaves no background sample where 1x shows none.
// RDRAM equals 1x at every factor for all of them.
//
// --scales 8 runs 8x instead of 2x and 4x, in the heavy tier: an 8x renderer on
// lavapipe needs more than the 4 GB the unit suite runs under. Exit 77 (skip) when no lavapipe ICD is installed. The test
// never selects a hardware driver.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <algorithm>
#include <cmath>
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
constexpr unsigned FB_WIDTH = 320;
constexpr unsigned FB_HEIGHT = 240;
constexpr uint32_t FB_BYTES = FB_WIDTH * FB_HEIGHT * 2;
constexpr uint32_t FB_ADDR = 0x200000;

unsigned failures;

void fail(const std::string &message)
{
	fprintf(stderr, "FAIL: %s\n", message.c_str());
	failures++;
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

struct Point
{
	int x, y; // quarter pixels
};

// Flat triangle (command 0x08) the way the microcode sets it up: the major
// edge joins the top and bottom vertex, XH and XM are taken at the scanline
// that holds YH, XL at YM.
enum class Surface
{
	Flat,
	Shaded,  // red changes along X; the combiner does not use it, so the picture is that of Flat
	Textured // the combiner names the texture, but it cancels out
};

void triangle(CommandProcessor &cp, Point a, Point b, Point c, Surface surface = Surface::Flat)
{
	if (b.y < a.y) std::swap(a, b);
	if (c.y < a.y) std::swap(a, c);
	if (c.y < b.y) std::swap(b, c);
	const auto slope = [](Point p, Point q) { return q.y == p.y ? 0.0 : double(q.x - p.x) / double(q.y - p.y); };
	const auto fixed = [](double pixels) { return uint32_t(int32_t(std::lround(pixels * 65536.0))); };
	const double dxh = slope(a, c), dxm = slope(a, b), dxl = slope(b, c);
	const double top = double(a.y & 3) / 4.0;
	const bool left_major = double(b.x) > a.x + dxh * (b.y - a.y);
	const uint32_t command = surface == Surface::Shaded ? 0x0cu : surface == Surface::Textured ? 0x0au : 0x08u;
	std::vector<uint32_t> words = { (command << 24) | (left_major ? 1u << 23 : 0u) | uint32_t(c.y & 0x3fff),
	              (uint32_t(b.y & 0x3fff) << 16) | uint32_t(a.y & 0x3fff),
	              fixed(b.x / 4.0), fixed(dxl), fixed(a.x / 4.0 - dxh * top), fixed(dxh),
	              fixed(a.x / 4.0 - dxm * top), fixed(dxm) };
	if (surface != Surface::Flat)
		words.resize(words.size() + 16);
	if (surface == Surface::Shaded)
		words[8 + 2] = 1u << 16; // DrDx = 1
	cp.enqueue_command(unsigned(words.size()), words.data());
}

enum class Neighbour
{
	None,
	Left, // an arrow head on the bar's left edge
	Top   // a roof on its top edge
};

enum class Half
{
	Both,
	Upper,
	Lower
};

struct Case
{
	const char *name;
	int x0, y0, x1, y1; // quarter pixels
	bool aa;
	bool blended; // mixes with the picture behind it
	bool other_diagonal;
	bool selected; // reaches the end of its native pixels
	Neighbour neighbour;
	Surface surface = Surface::Flat;
	Half half = Half::Both;
};

const Case cases[] = {
	{ "whole pixels", 40, 40, 80, 60, false, false, false, true, Neighbour::None },
	{ ".25 corners", 41, 41, 81, 61, false, false, false, true, Neighbour::None },
	{ ".5 corners", 42, 42, 82, 62, false, false, true, true, Neighbour::None },
	{ ".75 corners", 43, 43, 83, 63, false, false, false, true, Neighbour::None },
	{ "right .25, bottom .75", 40, 40, 81, 63, false, false, true, true, Neighbour::None },
	{ "wide bar, one line high", 42, 42, 1003, 47, false, false, false, true, Neighbour::None },
	{ "wide bar, other diagonal", 42, 42, 1003, 47, false, false, true, true, Neighbour::None },
	{ "tall bar", 42, 42, 47, 603, false, false, true, true, Neighbour::None },
	{ "arrow head on the left edge", 41, 40, 81, 80, false, false, false, true, Neighbour::Left },
	{ "roof on the top edge", 40, 41, 80, 81, false, false, false, true, Neighbour::Top },
	{ "AA .5 corners", 42, 42, 82, 62, true, false, false, false, Neighbour::None },
	{ "blended .5 corners", 42, 42, 82, 62, false, true, false, false, Neighbour::None },
	{ "inside one column", 41, 40, 43, 200, false, false, false, false, Neighbour::None },
	{ "between two lines", 40, 41, 200, 43, false, false, false, false, Neighbour::None },
	{ "shaded .5 corners", 42, 42, 82, 62, false, false, false, false, Neighbour::None, Surface::Shaded },
	// A textured draw between two flat ones: each is judged by its own combiner.
	{ "textured .5 corners", 42, 42, 82, 62, false, false, false, false, Neighbour::None, Surface::Textured },
	{ "flat after textured", 42, 42, 82, 62, false, false, false, true, Neighbour::None },
	{ "needle, upper", 42, 42, 1003, 47, false, false, false, true, Neighbour::None, Surface::Flat, Half::Upper },
	{ "needle, lower", 42, 42, 1003, 47, false, false, false, true, Neighbour::None, Surface::Flat, Half::Lower },
	{ "needle, other upper", 42, 42, 1003, 47, false, false, true, true, Neighbour::None, Surface::Flat, Half::Upper },
	{ "needle, other lower", 42, 42, 1003, 47, false, false, true, true, Neighbour::None, Surface::Flat, Half::Lower },
	{ "tall needle, upper", 43, 41, 50, 603, false, false, false, true, Neighbour::None, Surface::Flat, Half::Upper },
	{ "tall needle, lower", 43, 41, 50, 603, false, false, false, true, Neighbour::None, Surface::Flat, Half::Lower },
	{ "tall needle, other upper", 43, 41, 50, 603, false, false, true, true, Neighbour::None, Surface::Flat, Half::Upper },
	{ "tall needle, other lower", 43, 41, 50, 603, false, false, true, true, Neighbour::None, Surface::Flat, Half::Lower },
	{ "shallow, upper", 48, 64, 229, 74, false, false, false, true, Neighbour::None, Surface::Flat, Half::Upper },
	{ "shallow, lower", 48, 64, 229, 74, false, false, false, true, Neighbour::None, Surface::Flat, Half::Lower },
	{ "inside a column it draws", 868, 511, 869, 811, false, false, true, true, Neighbour::None },
	// Its added row starts one native pixel, and here one tile, left of its slanted edge at line 42.
	{ "tile border under the tip, upper", 261, 162, 265, 170, false, false, true, true, Neighbour::None, Surface::Flat, Half::Upper },
	{ "pointer, upper", 1089, 649, 1101, 661, false, false, false, true, Neighbour::None, Surface::Flat, Half::Upper },
	{ "pointer, lower", 1089, 649, 1101, 661, false, false, false, true, Neighbour::None, Surface::Flat, Half::Lower },
	{ "pointer, other upper", 1089, 649, 1101, 661, false, false, true, true, Neighbour::None, Surface::Flat, Half::Upper },
	{ "pointer, other lower", 1089, 649, 1101, 661, false, false, true, true, Neighbour::None, Surface::Flat, Half::Lower },
};

void draw(CommandProcessor &cp, const Case &c)
{
	enqueue(cp, { (0x3fu << 24) | (2u << 19) | (FB_WIDTH - 1), FB_ADDR });       // SetColorImage: RGBA16
	enqueue(cp, { 0x2du << 24, (FB_WIDTH << 14) | (FB_HEIGHT << 2) });            // SetScissor
	// Black, in the upscaled picture too: SetOtherModes FILL, SetFillColor, FillRectangle.
	enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });
	enqueue(cp, { 0x37u << 24, 0x00010001u });
	enqueue(cp, { (0x36u << 24) | ((FB_WIDTH - 1) << 14) | ((FB_HEIGHT - 1) << 2), 0 });
	enqueue(cp, { 0x27u << 24, 0 });                                              // SyncPipe
	// SetOtherModes: 1-cycle, no dither. Blended: colour * alpha + memory * (1 - alpha), forced.
	const uint32_t blend = (0u << 30) | (0u << 26) | (1u << 22) | (0u << 18) | (1u << 14) | (1u << 6);
	enqueue(cp, { (0x2fu << 24) | (3u << 6) | (3u << 4), (c.blended ? blend : 0u) | (c.aa ? 1u << 3 : 0u) });
	// SetCombine: colour and alpha = PRIMITIVE, colour + (TEXEL0 - TEXEL0) * 0 where textured.
	const uint32_t a = c.surface == Surface::Textured ? 1u : 15u;
	enqueue(cp, { (0x3cu << 24) | (a << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (a << 5) | 31u,
	              (a << 28) | (a << 24) | (7u << 21) | (7u << 18) | (3u << 15) | (7u << 12) | (3u << 9) |
	              (3u << 6) | (7u << 3) | 3u });
	enqueue(cp, { 0x3au << 24, c.blended ? 0xf80000c0u : 0xf80000ffu });          // SetPrimColor
	const Point tl = { c.x0, c.y0 }, tr = { c.x1, c.y0 };
	const Point bl = { c.x0, c.y1 }, br = { c.x1, c.y1 };
	if (c.half != Half::Lower)
		triangle(cp, tl, tr, c.other_diagonal ? br : bl, c.surface);
	if (c.half != Half::Upper)
		triangle(cp, c.other_diagonal ? tl : tr, bl, br, c.surface);
	if (c.neighbour == Neighbour::Left)
		triangle(cp, tl, bl, { c.x0 - 21, (c.y0 + c.y1) / 2 });
	if (c.neighbour == Neighbour::Top)
		triangle(cp, tl, tr, { (c.x0 + c.x1) / 2, c.y0 - 21 });
	enqueue(cp, { 0x29u << 24, 0 });                                              // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// NTSC 320x240 timing, every VI filter off: a sample appears in two output columns.
std::vector<RGBA> scan(CommandProcessor &cp, unsigned &width, unsigned &height)
{
	cp.set_vi_register(VIRegister::Control, VI_CONTROL_TYPE_RGBA5551_BIT | VI_CONTROL_AA_MODE_RESAMP_REPLICATE_BIT);
	cp.set_vi_register(VIRegister::Origin, FB_ADDR);
	cp.set_vi_register(VIRegister::Width, FB_WIDTH);
	cp.set_vi_register(VIRegister::VSync, 0x20d);
	cp.set_vi_register(VIRegister::HSync, 0xc15);
	cp.set_vi_register(VIRegister::Leap, 0x0c150c15);
	cp.set_vi_register(VIRegister::HStart, 0x006c02ec);
	cp.set_vi_register(VIRegister::VStart, 0x00220202);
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

// Two output columns are one sample.
struct Samples
{
	const std::vector<RGBA> &colors;
	int scale;
	bool at(int x, int y) const { return colors[size_t(y) * 640 * scale + 2 * x].r != 0; }
};

// A half drawn alone against the same triangle with a shade that changes, which
// is not selected. Returns the samples that are not as expected:
// - it keeps every sample of that triangle;
// - it adds samples only in native pixels that 1x draws, and there only below
//   its bottom edge and on native lines where 1x draws its right column;
// - of those pixels it fills all that lies past its right or bottom edge.
unsigned lone_half_errors(const Case &c, const Samples &native, const Samples &got, const Samples &plain)
{
	const int k = got.scale;
	const int x0 = (c.x0 + 3) / 4, y0 = (c.y0 + 3) / 4; // the first native column and line
	const int last_column = (c.x1 + 3) / 4 - 1;
	unsigned wrong = 0;
	for (int y = 0; y < 240 * k; y++)
		for (int x = 0; x < 320 * k; x++)
		{
			const bool drawn_1x = native.at(x / k, y / k);
			// What lies before the first native column or line goes with that one.
			const bool pixel = drawn_1x || native.at(std::max(x / k, x0), std::max(y / k, y0));
			const bool past_right = 4 * x >= c.x1 * k, past_bottom = 4 * y >= c.y1 * k;
			const bool right_drawn = (c.x1 & 3) != 0 && native.at(last_column, std::max(y / k, y0));
			const bool may_add = pixel && (right_drawn || past_bottom);
			const bool must_add = (drawn_1x && past_right) || (pixel && past_bottom && 4 * x >= c.x0 * k);
			if (got.at(x, y))
				wrong += !plain.at(x, y) && !may_add;
			else
				wrong += plain.at(x, y) || must_add;
		}
	return wrong;
}

struct Gpu
{
	Vulkan::Context context;
	Vulkan::Device device;
};
}

int main(int argc, char **argv)
{
	const bool heavy = argc == 3 && strcmp(argv[1], "--scales") == 0 && strcmp(argv[2], "8") == 0;
	if (argc > 1 && !heavy)
	{
		fprintf(stderr, "usage: %s [--scales 8]\n", argv[0]);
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
	if (!Vulkan::Context::init_loader(nullptr))
	{
		printf("SKIP: no Vulkan loader.\n");
		return 77;
	}

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	std::vector<std::vector<RGBA>> native(std::size(cases));
	std::vector<std::vector<uint8_t>> native_rdram(std::size(cases));
	struct Run
	{
		unsigned scale;
		CommandProcessorFlags flags;
	};
	std::vector<Run> runs = { { 1, CommandProcessorFlags(0) } };
	if (heavy)
		runs.push_back({ 8, COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT });
	else
	{
		runs.push_back({ 2, COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT });
		runs.push_back({ 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT });
	}
	for (const Run &run : runs)
	{
		// A device per factor: lavapipe keeps every pipeline a device has used.
		std::unique_ptr<Gpu> gpu(new Gpu);
		gpu->context.set_system_handles({});
		std::unique_ptr<CommandProcessor> cp;
		if (gpu->context.init_instance_and_device(nullptr, 0, nullptr, 0))
		{
			gpu->device.set_context(gpu->context);
			cp.reset(new CommandProcessor(gpu->device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, run.flags));
		}
		if (!cp || !cp->device_is_supported())
		{
			free(rdram);
			if (run.scale > 1)
			{
				fprintf(stderr, "FAIL: no renderer at %ux\n", run.scale);
				return 1;
			}
			printf("SKIP: lavapipe does not support the renderer.\n");
			return 77;
		}
		for (size_t i = 0; i < std::size(cases); i++)
		{
			const Case &c = cases[i];
			const std::string where = std::string(c.name) + " " + std::to_string(run.scale) + "x";
			memset(rdram, 0, RDRAM_SIZE);
			draw(*cp, c);
			unsigned w = 0, h = 0;
			const std::vector<RGBA> colors = scan(*cp, w, h);
			if (w != 640 * run.scale || h != 240 * run.scale || colors.size() != size_t(w) * h)
			{
				fail(where + ": scanout size " + std::to_string(w) + "x" + std::to_string(h));
				continue;
			}
			const std::vector<uint8_t> image(rdram + FB_ADDR, rdram + FB_ADDR + FB_BYTES);
			if (run.scale == 1)
			{
				unsigned drawn = 0;
				for (const RGBA &p : colors)
					drawn += p.r != 0;
				if ((drawn != 0) != ((c.x0 + 3) / 4 < (c.x1 + 3) / 4 && (c.y0 + 3) / 4 < (c.y1 + 3) / 4))
					fail(where + ": the native pass draws a pixel only where its first sample is inside");
				native[i] = colors;
				native_rdram[i] = image;
				continue;
			}
			if (image != native_rdram[i])
				fail(where + ": RDRAM differs from 1x");
			if (c.half != Half::Both)
			{
				Case control = c;
				control.surface = Surface::Shaded;
				draw(*cp, control);
				unsigned cw = 0, ch = 0;
				const std::vector<RGBA> plain = scan(*cp, cw, ch);
				if (cw != w || ch != h || plain.size() != colors.size())
				{
					fail(where + ": scanout size of the control");
					continue;
				}
				const int scale = int(run.scale);
				const unsigned wrong = lone_half_errors(c, { native[i], 1 }, { colors, scale }, { plain, scale });
				printf("%s: %u samples off\n", where.c_str(), wrong);
				if (wrong)
					fail(where + ": a half drawn alone shows more or less than 1x past its edges");
				continue;
			}
			// Edges in samples: a sample is drawn when it starts inside the shape.
			const int k = int(run.scale);
			const auto edge = [&](int quarters) { return (quarters * k + 3) / 4; };
			const auto pixel_end = [&](int quarters) { return (quarters + 3) / 4 * k; };
			const int x0 = edge(c.x0), y0 = edge(c.y0);
			const int x1 = c.selected ? pixel_end(c.x1) : edge(c.x1);
			const int y1 = c.selected ? pixel_end(c.y1) : edge(c.y1);
			unsigned wrong = 0, holes = 0;
			for (int y = 0; y < int(h); y++)
				for (int x = 0; x < int(w / 2); x++)
				{
					// Two output columns are one sample.
					const bool drawn = colors[size_t(y) * w + 2 * x].r != 0;
					const bool drawn_1x = native[i][size_t(y / k) * 640 + 2 * (x / k)].r != 0;
					wrong += drawn != (x >= x0 && x < x1 && y >= y0 && y < y1);
					// Beside the neighbour's slanted sides 1x is a staircase; only the bar's own columns and rows count.
					const bool beside = c.neighbour == Neighbour::Left ? y >= y0 + k && y < y1 - k && x >= x0 - k :
					                                                     x >= x0 + k && x < x1 - k && y >= y0 - k;
					holes += beside && drawn_1x && !drawn;
				}
			printf("%s: %u samples off the expected edges, %u holes\n", where.c_str(), wrong, holes);
			if (c.neighbour == Neighbour::None && wrong)
				fail(where + ": the shape's edges are not where they belong");
			if (c.neighbour != Neighbour::None && holes)
				fail(where + ": background shows between the bar and its neighbour");
		}
	}
	free(rdram);
	if (failures)
		fprintf(stderr, "%u failures\n", failures);
	return failures ? 1 : 0;
}
