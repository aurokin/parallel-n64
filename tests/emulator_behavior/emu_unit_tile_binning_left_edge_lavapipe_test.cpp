// SPDX-License-Identifier: MIT
//
// Triangles whose edge starts left of the screen and crosses into it, through the
// real renderer on lavapipe. Tile binning took such an edge for an arithmetic
// overflow and binned the triangle across the whole scissor. A batch of them
// overran the list of tiles, whose room the CPU had counted from the triangles'
// real extent, and tiles came out black or with another triangle's pixels.
// Onegai Monsters' cutscenes showed it.
//
// The same fan of triangles is drawn as one batch and as one batch each, which
// never fills the list. Both pictures must be the same at 1x, 2x and 4x.
// A second fan has a middle vertex. An edge that really overflows must still
// count as one: its triangle keeps all its tiles.
//
// Exit 77 (skip) when no lavapipe ICD is installed. The test never selects a
// hardware driver.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

using namespace RDP;

namespace
{
constexpr size_t RDRAM_SIZE = 8 * 1024 * 1024;
constexpr unsigned FB_WIDTH = 640, FB_HEIGHT = 480;
constexpr uint32_t FB_ADDR = 0x200000, OTHER_ADDR = 0x600000;
constexpr unsigned TRIANGLES = 48;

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

void set_color_image(CommandProcessor &cp, uint32_t addr)
{
	enqueue(cp, { (0x3fu << 24) | (2u << 19) | (FB_WIDTH - 1), addr }); // RGBA5551
}

// Upright left edge at x = -8, right edge from x = -8 at the top to 8 + 3 * i at
// the bottom. The widest comes first, so each stays visible beside the next.
// With a knee, the right edge goes on at half the slope from the middle line.
void draw_fan(CommandProcessor &cp, bool knee, bool one_batch)
{
	set_color_image(cp, FB_ADDR);
	enqueue(cp, { 0x2du << 24, (FB_WIDTH << 14) | (FB_HEIGHT << 2) }); // SetScissor
	enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });                    // SetOtherModes: fill
	enqueue(cp, { 0x37u << 24, 0x00010001 });
	enqueue(cp, { (0x36u << 24) | ((FB_WIDTH - 1) << 14) | ((FB_HEIGHT - 1) << 2), 0 });
	enqueue(cp, { 0x27u << 24, 0 });
	for (unsigned i = TRIANGLES; i-- > 0;)
	{
		if (!one_batch)
		{
			set_color_image(cp, OTHER_ADDR);
			set_color_image(cp, FB_ADDR);
		}
		const uint32_t colour = ((i % 31 + 1) << 11) | ((31 - i % 31) << 6) | ((i * 7 % 31 + 1) << 1) | 1u;
		const uint32_t left = uint32_t(-8) << 16, slope = ((16 + 3 * i) << 16) / FB_HEIGHT, bottom = FB_HEIGHT << 2;
		enqueue(cp, { 0x27u << 24, 0 });
		enqueue(cp, { 0x37u << 24, (colour << 16) | colour });
		if (knee)
			enqueue(cp, { (0x08u << 24) | (1u << 23) | bottom, (bottom / 2) << 16, left + slope * (FB_HEIGHT / 2), slope / 2, left, 0, left, slope });
		else
			enqueue(cp, { (0x08u << 24) | (1u << 23) | bottom, bottom << 16, left, slope, left, 0, left, slope });
	}
	enqueue(cp, { 0x29u << 24, 0 }); // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// One triangle, 64 lines high: upright left edge at x = left, right edge 4070
// pixels further right with every line. Its position passes 2^31 in the 16.16
// format, where the low word alone reads as a point left of the screen.
void draw_flat(CommandProcessor &cp, int left)
{
	set_color_image(cp, FB_ADDR);
	enqueue(cp, { 0x2du << 24, (FB_WIDTH << 14) | (FB_HEIGHT << 2) }); // SetScissor
	enqueue(cp, { (0x2fu << 24) | (3u << 20), 0 });                    // SetOtherModes: fill
	enqueue(cp, { 0x37u << 24, 0x00010001 });
	enqueue(cp, { (0x36u << 24) | ((FB_WIDTH - 1) << 14) | ((FB_HEIGHT - 1) << 2), 0 });
	enqueue(cp, { 0x27u << 24, 0 });
	enqueue(cp, { 0x37u << 24, 0xffffffffu });
	const uint32_t x = uint32_t(left) << 16, slope = 4070u << 16, bottom = 64 << 2;
	enqueue(cp, { (0x08u << 24) | (1u << 23) | bottom, bottom << 16, x, slope, x, 0, x, slope });
	enqueue(cp, { 0x29u << 24, 0 }); // SyncFull
	cp.wait_for_timeline(cp.signal_timeline());
}

// The scanout of the colour image at fb_addr: NTSC 640x480 timing, RGBA5551,
// every VI filter off.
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
	cp.set_vi_register(VIRegister::XScale, 0x400);
	cp.set_vi_register(VIRegister::YScale, 0x800);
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

	struct Run
	{
		unsigned scale;
		CommandProcessorFlags flags;
	};
	const Run runs[] = { { 1, CommandProcessorFlags(0) },
		                 { 2, COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT },
		                 { 4, COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT } };
	for (const Run &run : runs)
	{
		const std::string at = std::to_string(run.scale) + "x";
		const std::unique_ptr<Gpu> gpu = make_gpu();
		if (!gpu)
		{
			fail(at + ": lavapipe device creation failed");
			break;
		}
		std::unique_ptr<CommandProcessor> cp(new CommandProcessor(gpu->device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, run.flags));
		if (!cp->device_is_supported())
		{
			printf("SKIP: lavapipe does not support the renderer.\n");
			free(rdram);
			return 77;
		}
		unsigned width = 0, height = 0;
		for (bool knee : { false, true })
		{
			const std::string shape = at + (knee ? ", edge with a knee" : ", straight edge");
			std::vector<RGBA> pictures[2];
			for (unsigned one_batch = 0; one_batch < 2; one_batch++)
			{
				cp->begin_frame_context();
				draw_fan(*cp, knee, one_batch != 0);
				pictures[one_batch] = scan(*cp, FB_ADDR, width, height);
			}
			// Steps along the last line but a few: the fan is there, one band per triangle.
			unsigned bands = 0, wrong = 0;
			const size_t line = size_t(height - 8 * run.scale) * width;
			for (unsigned x = 1; x < width && pictures[0].size() == size_t(width) * height; x++)
				bands += memcmp(&pictures[0][line + x], &pictures[0][line + x - 1], 3) != 0;
			for (size_t i = 0; i < pictures[0].size() && i < pictures[1].size(); i++)
				wrong += memcmp(&pictures[0][i], &pictures[1][i], 3) != 0;
			printf("%s: %ux%u, %u bands, %u samples differ\n", shape.c_str(), width, height, bands, wrong);
			if (bands + 1 < TRIANGLES || pictures[0].size() != pictures[1].size())
				fail(shape + ": the fan is not in the scanout");
			if (wrong)
				fail(shape + ": one batch draws another picture than one batch per triangle");
		}

		// The steep edge passes the right border within the first line, so every
		// line is filled from the left edge to the border.
		// Only at 1x: span setup wraps X at 4,096 pixels and fills a row up to the
		// largest right edge of its four sub-rows. At 1x those lie about 1,017 pixels
		// apart, so one of them is always past the border. Above 1x they lie closer,
		// and a row whose four are all in the wrapped, negative half stays empty.
		for (int left : { -8, 8 })
		{
			if (run.scale != 1)
				continue;
			cp->begin_frame_context();
			draw_flat(*cp, left);
			const std::vector<RGBA> picture = scan(*cp, FB_ADDR, width, height);
			unsigned holes = 0;
			// The scanout shows every second line of the colour image; these are lines 2 to 45.
			for (unsigned y = 2; y < 24; y++)
				for (unsigned x = 16; x < width - 8; x++)
					holes += picture[size_t(y) * width + x].r < 128;
			printf("%s: steep edge from x = %d, %u samples missing\n", at.c_str(), left, holes);
			if (holes)
				fail(at + ": a steep edge loses tiles to an overflow");
		}
	}
	free(rdram);
	if (failures)
		return 1;
	printf("PASS\n");
	return 0;
}
