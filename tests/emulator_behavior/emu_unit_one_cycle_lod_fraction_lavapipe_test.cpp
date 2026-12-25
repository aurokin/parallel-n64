// SPDX-License-Identifier: MIT
//
// LOD_FRACTION as a combiner input in 1-cycle mode, through the real renderer
// on lavapipe. 1-cycle mode runs the second cycle's selectors, and krom's
// Cycle1TextureRectangle ROMs multiply the texture's alpha by LOD_FRACTION with
// texture LOD off: their pictures show the texture, so the fraction is 0xff.
// Who made the pictures is not known, so the values below are not
// hardware-verified (docs/ISSUE_LOG.md).
//
// Every block is drawn three ways: 1-cycle with the fraction as colour, 1-cycle
// with it as alpha under a blend with black, and 2-cycle as the control. All
// three have to show the same fraction, with texture LOD off and on: at 1x in
// RDRAM and at 4x in the scanout, where the steps still span a native pixel.
//
// The coordinates step along S only. The renderer takes the larger of the step
// across and the step down the screen in both modes; the reference model counts
// only the step across in 1-cycle mode, and no console capture settles it.
//
// Exit 77 (skip) when no lavapipe ICD is installed. The test never selects a
// hardware driver.
#include "native_lod_wrap_scene.hpp"
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <string>
#include <unistd.h>

using namespace RDP;
namespace scene = native_lod_wrap;

namespace
{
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

struct Case
{
	const char *name;
	bool rectangle;     // else a triangle with two upright edges
	unsigned max_level; // a texture rectangle's is always 0
	double step;        // texels per pixel along S
	uint8_t fraction;
};

const Case cases[] = {
	{ "rectangle, one texel per pixel", true, 0, 1.0, 0xff },
	{ "rectangle, half a texel per pixel", true, 0, 0.5, 0xff },
	{ "triangle without mip levels", false, 0, 1.0, 0xff },
	{ "triangle, magnified", false, 1, 0.5, 0x00 },
	{ "triangle, one texel per pixel", false, 1, 1.0, 0x00 },
	{ "triangle, 1.5 texels per pixel", false, 1, 1.5, 0x80 },
	{ "triangle, past the last level", false, 1, 4.0, 0xff },
};

enum class Way
{
	Colour,
	Alpha,
	TwoCycle
};

const char *name(Way way)
{
	return way == Way::Colour ? "1-cycle colour" : way == Way::Alpha ? "1-cycle alpha" : "2-cycle colour";
}

// The scene's setup up to its first draw, then one block per case.
std::vector<scene::Command> commands(Way way, bool tex_lod_en)
{
	std::vector<scene::Command> c;
	for (scene::Command &command : scene::commands())
	{
		if ((command[0] >> 24) == 0x37u)
			command[1] = 0; // a black screen, for the blend
		if ((command[0] >> 24) == 0x0au)
			break;
		c.push_back(command);
	}
	// SetOtherModes: point, bi_lerp 0/1, no dither; the blender passes the pixel
	// through, or mixes it with the screen by its alpha.
	c.push_back({ (0x2fu << 24) | (way == Way::TwoCycle ? 1u << 20 : 0u) | (tex_lod_en ? 1u << 16 : 0u) |
	                      (1u << 11) | (1u << 10) | (3u << 6) | (3u << 4),
	              way == Way::Alpha ? (1u << 22) | (1u << 14) | (1u << 6) : 0u });
	// SetCombine. First cycle: 0, alpha 1. Second cycle: colour 1 * LOD_FRACTION
	// and alpha 1, or colour 1 and alpha 1 * LOD_FRACTION.
	const bool alpha = way == Way::Alpha;
	const uint32_t rgb_a = 6, rgb_c = alpha ? 31 : 13, rgb_d = alpha ? 6 : 7;
	const uint32_t alpha_a = 6, alpha_c = alpha ? 0 : 7, alpha_d = alpha ? 7 : 6;
	c.push_back({ (0x3cu << 24) | (15u << 20) | (31u << 15) | (7u << 12) | (7u << 9) | (rgb_a << 5) | rgb_c,
	              (15u << 28) | (15u << 24) | (alpha_a << 21) | (alpha_c << 18) | (7u << 15) | (7u << 12) |
	              (6u << 9) | (rgb_d << 6) | (7u << 3) | alpha_d });
	for (size_t i = 0; i < std::size(cases); i++)
	{
		const Case &k = cases[i];
		const uint32_t y = scene::band_y(i), x = scene::BAND_X;
		if (k.rectangle)
		{
			c.push_back({ (0x24u << 24) | ((x + scene::BAND_W) << 14) | ((y + scene::BAND_H) << 2), (x << 14) | (y << 2), 0,
			              (uint32_t(k.step * 0x400) << 16) | 0x400u });
			continue;
		}
		scene::Command draw = scene::triangle({ k.name, true, 0.0, k.step * 32.0, 0.0, 0.0, 0.0, "" }, y);
		draw[0] = (draw[0] & ~(7u << 19)) | (k.max_level << 19);
		c.push_back(draw);
	}
	c.push_back({ 0x29u << 24, 0 }); // SyncFull
	return c;
}

// The scanout of the scene's colour image: NTSC 320x240 timing, RGBA8888, every
// VI filter off. Each colour-image sample appears in two output columns.
std::vector<RGBA> scan(CommandProcessor &cp, unsigned &width, unsigned &height)
{
	cp.set_vi_register(VIRegister::Control, VI_CONTROL_TYPE_RGBA8888_BIT | VI_CONTROL_AA_MODE_RESAMP_REPLICATE_BIT);
	cp.set_vi_register(VIRegister::Origin, scene::FB_ADDR);
	cp.set_vi_register(VIRegister::Width, scene::FB_WIDTH);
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

// The blender keeps the upper five bits of the alpha.
bool shows(int r, int g, int b, const Case &c, Way way)
{
	return std::abs(r - int(c.fraction)) <= (way == Way::Alpha ? 8 : 0) && g == r && b == r;
}

void report(unsigned scale, bool tex_lod_en, Way way, const Case &c, unsigned middle, unsigned wrong)
{
	const std::string what = std::to_string(scale) + "x, " + name(way) + ", texture LOD " + (tex_lod_en ? "on, " : "off, ") + c.name;
	printf("%s: %02x, want %02x, %u samples wrong\n", what.c_str(), middle, c.fraction, wrong);
	if (wrong)
		fail(what);
}

// Every pixel of each block, in RDRAM.
void check_rdram(const uint8_t *rdram, bool tex_lod_en, Way way)
{
	for (size_t i = 0; i < std::size(cases); i++)
	{
		unsigned wrong = 0;
		for (unsigned v = 0; v < scene::BAND_H; v++)
			for (unsigned u = 0; u < scene::BAND_W; u++)
			{
				const scene::RGBA8 got = scene::pixel(rdram, scene::BAND_X + u, scene::band_y(i) + v);
				wrong += !shows(got.r, got.g, got.b, cases[i], way);
			}
		report(1, tex_lod_en, way, cases[i],
		       scene::pixel(rdram, scene::BAND_X + scene::BAND_W / 2, scene::band_y(i) + scene::BAND_H / 2).r, wrong);
	}
}

// Every sample of each block, less a native pixel along its edges.
void check_scanout(CommandProcessor &cp, unsigned scale, bool tex_lod_en, Way way)
{
	unsigned w = 0, h = 0;
	const std::vector<RGBA> colors = scan(cp, w, h);
	// The first block is white on a black screen, so it gives the picture's offset.
	size_t first = 0;
	while (first < colors.size() && !colors[first].r)
		first++;
	const unsigned last_row = (scene::band_y(std::size(cases) - 1) - scene::band_y(0) + scene::BAND_H) * scale;
	if (w != 640 * scale || first == colors.size() || first % w + 2 * scale * scene::BAND_W > w || first / w + last_row > h)
	{
		fail(std::string(name(way)) + ": the blocks are not in the scanout");
		return;
	}
	for (size_t i = 0; i < std::size(cases); i++)
	{
		const size_t start = first + size_t(scene::band_y(i) - scene::band_y(0)) * scale * w;
		unsigned wrong = 0;
		for (unsigned y = scale; y < (scene::BAND_H - 1) * scale; y++)
			for (unsigned x = 2 * scale; x < 2 * scale * (scene::BAND_W - 1); x++)
			{
				const RGBA got = colors[start + size_t(y) * w + x];
				wrong += !shows(got.r, got.g, got.b, cases[i], way);
			}
		report(scale, tex_lod_en, way, cases[i],
		       colors[start + size_t(scene::BAND_H / 2 * scale) * w + scene::BAND_W * scale].r, wrong);
	}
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

	Vulkan::Context context;
	Vulkan::Device device;
	if (!Vulkan::Context::init_loader(nullptr))
	{
		printf("SKIP: no Vulkan loader.\n");
		return 77;
	}
	context.set_system_handles({});
	if (!context.init_instance_and_device(nullptr, 0, nullptr, 0))
	{
		printf("SKIP: lavapipe device creation failed.\n");
		return 77;
	}
	device.set_context(context);
	printf("device %s\n", context.get_gpu_props().deviceName);

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, scene::RDRAM_SIZE));
	for (const unsigned scale : { 1u, 4u })
		for (const bool tex_lod_en : { false, true })
			for (const Way way : { Way::Colour, Way::Alpha, Way::TwoCycle })
			{
				scene::init_rdram(rdram);
				std::unique_ptr<CommandProcessor> cp(new CommandProcessor(
						device, rdram, 0, scene::RDRAM_SIZE, scene::RDRAM_SIZE / 2,
						scale == 4 ? COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT : CommandProcessorFlags(0)));
				if (!cp->device_is_supported())
				{
					fail("lavapipe does not support the renderer");
					free(rdram);
					return 1;
				}
				Quirks quirks;
				quirks.set_native_texture_lod(true);
				cp->set_quirks(quirks);
				for (const scene::Command &c : commands(way, tex_lod_en))
					cp->enqueue_command(unsigned(c.size()), c.data());
				cp->wait_for_timeline(cp->signal_timeline());
				cp->idle();
				if (scale == 1)
					check_rdram(static_cast<const uint8_t *>(cp->begin_read_rdram()), tex_lod_en, way);
				else
					check_scanout(*cp, scale, tex_lod_en, way);
			}
	free(rdram);
	if (failures)
	{
		fprintf(stderr, "%u failures\n", failures);
		return 1;
	}
	return 0;
}
