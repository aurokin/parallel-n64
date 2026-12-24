// SPDX-License-Identifier: MIT
//
// What the second combiner cycle of 2-cycle mode reads, through the real
// renderer on lavapipe. The texels move one stage along the pipeline between
// the cycles: TEXEL0 is this pixel's TEXEL1, and TEXEL1 is the next pixel's
// TEXEL0. Monster Truck Madness 64 draws its text through that TEXEL1; read
// from this pixel, every letter shows a column of the one before it.
//
// Tile 0 is a red ramp along S, tile 1 a green one. A point-sampled 8x8 texture
// rectangle is drawn at 1x, 2x and 4x, with native texture rectangles off and
// on. Every sample of a native pixel shows the 1x pixel. The same block is drawn
// as a triangle too, once with its spans left to right and once right to left.
// There the next pixel is the next output pixel: the native one would show
// distant textures twice above 1x, as it did in Tony Hawk's Pro Skater.
//
// Exit 77 (skip) when no lavapipe ICD is installed. The test never selects a
// hardware driver.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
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
constexpr uint32_t FB_BYTES = FB_WIDTH * FB_HEIGHT * 4;
constexpr unsigned X0 = 8, Y0 = 8, SIZE = 8, S0 = 2;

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

uint8_t expand5(unsigned c)
{
	return uint8_t((c << 3) | (c >> 2));
}

unsigned ramp5(int s) { return 1 + (unsigned(s) & (TEX_DIM - 1)); }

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

struct Case
{
	const char *name;
	unsigned a0, b0, c0, d0; // first cycle, colour: (a - b) * c + d
	unsigned a1, b1, c1, d1; // second cycle
};

constexpr unsigned COMBINED = 0, TEXEL0 = 1, TEXEL1 = 2, ZERO_AB = 15, ZERO_C = 31, ZERO_D = 7;

const Case cases[] = {
	{ "TEXEL1", ZERO_AB, ZERO_AB, ZERO_C, ZERO_D, ZERO_AB, ZERO_AB, ZERO_C, TEXEL1 },
	{ "TEXEL0", ZERO_AB, ZERO_AB, ZERO_C, ZERO_D, ZERO_AB, ZERO_AB, ZERO_C, TEXEL0 },
	// All three texels in one draw: this pixel's TEXEL0 plus the next pixel's.
	{ "TEXEL0 and next TEXEL0", ZERO_AB, ZERO_AB, ZERO_C, TEXEL0, TEXEL1, COMBINED, TEXEL1, COMBINED },
	{ "TEXEL1 and next TEXEL0", ZERO_AB, ZERO_AB, ZERO_C, TEXEL1, ZERO_AB, ZERO_AB, ZERO_C, TEXEL1 },
	{ "both of the second cycle", ZERO_AB, ZERO_AB, ZERO_C, ZERO_D, TEXEL0, ZERO_AB, TEXEL0, TEXEL1 },
};

int channel(unsigned selector, int zero, int combined, int texel0, int texel1)
{
	return selector == unsigned(zero) ? 0 : selector == COMBINED ? combined : selector == TEXEL0 ? texel0 : texel1;
}

int cycle(unsigned a, unsigned b, unsigned c, unsigned d, int combined, int texel0, int texel1)
{
	const int A = channel(a, ZERO_AB, combined, texel0, texel1), B = channel(b, ZERO_AB, combined, texel0, texel1);
	const int C = channel(c, ZERO_C, combined, texel0, texel1), D = channel(d, ZERO_D, combined, texel0, texel1);
	const int v = ((A - B) * C + (D << 8) + 0x80) >> 8;
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

// A triangle's span runs away from its major edge, so "next" is the pixel to
// the left where that edge is on the right.
enum class Shape
{
	Rectangle,
	LeftToRight,
	RightToLeft
};

const char *name(Shape shape)
{
	return shape == Shape::Rectangle ? "" : shape == Shape::LeftToRight ? "triangle, " : "triangle right to left, ";
}

// The colour at output pixel x of the block: red comes from tile 0, green from tile 1.
RGBA expected(const Case &c, Shape shape, int x, int scale)
{
	const auto texel = [&](int at) { return expand5(ramp5(int(S0) + (at + scale) / scale - 1)); };
	const int step = shape == Shape::Rectangle ? scale : shape == Shape::LeftToRight ? 1 : -1;
	const int here = texel(x), next = texel(x + step);
	const int red = cycle(c.a1, c.b1, c.c1, c.d1, cycle(c.a0, c.b0, c.c0, c.d0, 0, here, 0), 0, next);
	const int green = cycle(c.a1, c.b1, c.c1, c.d1, cycle(c.a0, c.b0, c.c0, c.d0, 0, 0, here), here, 0);
	return { uint8_t(red), uint8_t(green), 0, 0xff };
}

// The block of the texture rectangle as a triangle with two upright edges.
void draw_triangle(CommandProcessor &cp, bool left_major)
{
	const uint32_t major = (left_major ? X0 : X0 + SIZE) << 16, minor = (left_major ? X0 + SIZE : X0) << 16;
	const uint32_t bottom = (Y0 + SIZE) << 2, one_texel = 1u << 5;
	const uint32_t s = (left_major ? S0 : S0 + SIZE) << 5;
	enqueue(cp, { (0x0au << 24) | (uint32_t(left_major) << 23) | bottom, (bottom << 16) | (Y0 << 2),
	              minor, 0, major, 0, minor, 0,                             // XL, XH, XM and their slopes
	              s << 16, 0, one_texel << 16, 0, 0, 0, 0, 0,               // S, T, W; per pixel to the right
	              one_texel, 0, one_texel, 0, 0, 0, 0, 0 });                // T per line, along the edge and down
}

void draw(CommandProcessor &cp, const Case &c, Shape shape, uint32_t fb_addr)
{
	const uint32_t rgba = 0, b16 = 2, b32 = 3, line = TEX_DIM * 2 / 8, hi = (TEX_DIM - 1) << 2;
	enqueue(cp, { (0x3fu << 24) | (rgba << 21) | (b32 << 19) | (FB_WIDTH - 1), fb_addr });              // SetColorImage
	enqueue(cp, { 0x2du << 24, (FB_WIDTH << 14) | (FB_HEIGHT << 2) });                                  // SetScissor
	// SetOtherModes: 2-cycle, point, bi_lerp 0/1, no dither; the blender passes the pixel through.
	enqueue(cp, { (0x2fu << 24) | (1u << 20) | (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4), 0 });
	// SetCombine: the case's colour, alpha 1.
	enqueue(cp, { (0x3cu << 24) | (c.a0 << 20) | (c.c0 << 15) | (7u << 12) | (7u << 9) | (c.a1 << 5) | c.c1,
	              (c.b0 << 28) | (c.b1 << 24) | (7u << 21) | (7u << 18) | (c.d0 << 15) | (7u << 12) | (6u << 9) |
	              (c.d1 << 6) | (7u << 3) | 6u });
	for (uint32_t tile : { 0u, 1u })
	{
		// The halves of TMEM hold the two ramps.
		const uint32_t size = (rgba << 21) | (b16 << 19) | (line << 9) | (tile * 256), wrap = (4u << 14) | (4u << 4);
		enqueue(cp, { (0x3du << 24) | (rgba << 21) | (b16 << 19) | (TEX_DIM - 1),
		              TEXTURE_ADDR + tile * TEX_DIM * TEX_DIM * 2 });                                      // SetTextureImage
		enqueue(cp, { (0x35u << 24) | size, 7u << 24 });                                                  // SetTile 7
		enqueue(cp, { 0x31u << 24, 0 });                                                                  // SyncLoad
		enqueue(cp, { 0x34u << 24, (7u << 24) | (hi << 12) | hi });                                       // LoadTile 7
		enqueue(cp, { (0x35u << 24) | size, (tile << 24) | wrap });                                       // SetTile
		enqueue(cp, { 0x32u << 24, (tile << 24) | (hi << 12) | hi });                                     // SetTileSize
	}
	enqueue(cp, { 0x28u << 24, 0 });                                                                     // SyncTile
	if (shape != Shape::Rectangle)
		draw_triangle(cp, shape == Shape::LeftToRight);
	else
		enqueue(cp, { (0x24u << 24) | ((X0 + SIZE) << 14) | ((Y0 + SIZE) << 2), (X0 << 14) | (Y0 << 2),
		              (S0 << 21) | (2u << 5), (0x400u << 16) | 0x400u });                                // TextureRectangle
	enqueue(cp, { 0x29u << 24, 0 });                                                                     // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// The scanout of the colour image at fb_addr: NTSC 320x240 timing, RGBA8888,
// every VI filter off. Each colour-image sample appears in two output columns.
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
	{
		const std::unique_ptr<Gpu> gpu = make_gpu();
		if (!gpu)
		{
			printf("SKIP: lavapipe device creation failed.\n");
			return 77;
		}
		printf("device %s\n", gpu->context.get_gpu_props().deviceName);
	}

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(rdram, 0, RDRAM_SIZE);
	for (unsigned t = 0; t < TEX_DIM; t++)
		for (unsigned s = 0; s < TEX_DIM; s++)
		{
			write16(rdram, TEXTURE_ADDR + 2 * (t * TEX_DIM + s), rgba16(ramp5(int(s)), 0, 0));
			write16(rdram, TEXTURE_ADDR + 2 * ((t + TEX_DIM) * TEX_DIM + s), rgba16(0, ramp5(int(s)), 0));
		}

	struct Run
	{
		unsigned scale;
		CommandProcessorFlags flags;
		bool native_tex_rect;
	};
	const Run runs[] = { { 1, CommandProcessorFlags(0), false },
		                 { 2, COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT, false },
		                 { 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT, false },
		                 { 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT, true } };
	for (const Run &run : runs)
	{
		const std::string at = std::to_string(run.scale) + "x" + (run.native_tex_rect ? " snapped " : " ");
		const std::unique_ptr<Gpu> gpu = make_gpu();
		if (!gpu)
		{
			fail(at + "lavapipe device creation failed");
			break;
		}
		std::unique_ptr<CommandProcessor> cp(new CommandProcessor(gpu->device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, run.flags));
		if (!cp->device_is_supported())
		{
			printf("SKIP: lavapipe does not support the renderer.\n");
			free(rdram);
			return 77;
		}
		Quirks quirks;
		quirks.set_native_resolution_tex_rect(run.native_tex_rect);
		cp->set_quirks(quirks);
		for (size_t i = 0; i < 3 * std::size(cases); i++)
		{
			const Case &c = cases[i % std::size(cases)];
			const Shape shape = Shape(i / std::size(cases));
			const std::string what = at + name(shape) + c.name;
			const uint32_t fb = 0x200000 + uint32_t(i) * ((FB_BYTES + 0xffff) & ~0xffffu);
			memset(rdram + fb, 0, FB_BYTES);
			draw(*cp, c, shape, fb);
			unsigned w = 0, h = 0;
			const std::vector<RGBA> colors = scan(*cp, fb, w, h);
			// The drawn block is 2 * SIZE columns by SIZE rows of native pixels.
			const unsigned cols = 2 * SIZE * run.scale, rows = SIZE * run.scale;
			size_t first = 0;
			while (first < colors.size() && !(colors[first].r || colors[first].g || colors[first].b))
				first++;
			if (w != 640 * run.scale || first % w + cols > w || first / w + rows > h || first == colors.size())
			{
				fail(what + ": the block is not in the scanout");
				continue;
			}
			unsigned wrong = 0;
			for (unsigned y = 0; y < rows; y++)
				for (unsigned x = 0; x < cols; x++)
				{
					const int s = int(S0 + x / (2 * run.scale));
					const RGBA got = colors[first + size_t(y) * w + x], want = expected(c, shape, int(x / 2), int(run.scale));
					if (got.r == want.r && got.g == want.g && got.b == want.b)
						continue;
					if (!wrong++)
						fprintf(stderr, "%s: texel %d shows %02x%02x%02x, want %02x%02x%02x\n", what.c_str(), s,
						        got.r, got.g, got.b, want.r, want.g, want.b);
				}
			printf("%s: %u of %u samples wrong\n", what.c_str(), wrong, cols * rows);
			if (wrong)
				fail(what + ": wrong texels");
		}
	}
	free(rdram);
	if (failures)
	{
		fprintf(stderr, "%u failures\n", failures);
		return 1;
	}
	return 0;
}
