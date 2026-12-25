// SPDX-License-Identifier: MIT
//
// The VI's dither filter against its arithmetic, on lavapipe at 1x: a fully
// covered pixel's 8-bit colour plus, for each of its eight neighbours and in
// each channel, one if the neighbour's upper five bits are larger and minus one
// if they are smaller. A 16-bit picture has no lower three bits; a 32-bit one
// keeps them.
//
// Exit 0 on success, 1 on any failure, 77 without lavapipe.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace RDP;

namespace
{
constexpr size_t RDRAM_SIZE = 4 * 1024 * 1024;
constexpr uint32_t FB = 0x100000;
constexpr int WIDTH = 640, LINES = 200;
// The VI shows nothing in the eight columns at the left end and the seven at the right.
constexpr int LEFT = 8, RIGHT = WIDTH - 7;

std::string find_lavapipe_icd()
{
	if (const char *env = getenv("VK_LAVAPIPE_ICD"))
		return env;
	for (const char *path : { "/usr/share/vulkan/icd.d/lvp_icd.x86_64.json", "/usr/share/vulkan/icd.d/lvp_icd.json" })
		if (FILE *f = fopen(path, "r"))
		{
			fclose(f);
			return path;
		}
	return {};
}

// Channel c (red first) of the framebuffer's pixel, as 8 bits.
int channel(const uint8_t *rdram, bool rgba32, int x, int y, int c)
{
	const int index = y * WIDTH + x;
	if (rgba32)
	{
		uint32_t word;
		memcpy(&word, rdram + FB + index * 4, 4);
		return (word >> (24 - 8 * c)) & 0xff;
	}
	uint16_t half;
	memcpy(&half, rdram + ((FB + index * 2) ^ 2), 2);
	return ((half >> (11 - 5 * c)) & 0x1f) << 3;
}

int expected(const uint8_t *rdram, bool rgba32, bool filter, int x, int y, int c)
{
	const int mid = channel(rdram, rgba32, x, y, c);
	int value = mid;
	for (int dy = -1; filter && dy <= 1; dy++)
		for (int dx = -1; dx <= 1; dx++)
		{
			const int other = channel(rdram, rgba32, x + dx, y + dy, c);
			value += int((other >> 3) > (mid >> 3)) - int((other >> 3) < (mid >> 3));
		}
	return value;
}

unsigned run(CommandProcessor &cp, uint8_t *rdram, bool rgba32, bool filter, bool smooth)
{
	std::mt19937 rng(1);
	cp.wait_for_timeline(cp.signal_timeline());
	// Noise reaches every sum; a slow ramp has neighbours that differ only below the upper five bits.
	for (uint32_t i = 0; i < 0x100000 / 4; i++)
	{
		uint32_t word = uint32_t(rng());
		if (smooth)
			word = 0x01010101u * ((i % WIDTH) * 255 / WIDTH);
		memcpy(rdram + FB - 0x1000 + i * 4, &word, 4);
	}

	const uint32_t registers[unsigned(VIRegister::Count)] = {
		(rgba32 ? 3u : 2u) | (3u << 8) | (filter ? 1u << 16 : 0u), // no antialiasing: every pixel counts as covered
		FB, WIDTH, 2, 0, 0x03e52239, 0x20d, 0xc15, 0x0c150c15,
		(108u << 16) | (108 + WIDTH), (34u << 16) | (34 + 2 * LINES), 0x000e0204, 0x400, 0x400,
	};
	for (unsigned i = 0; i < unsigned(VIRegister::Count); i++)
		cp.set_vi_register(VIRegister(i), registers[i]);

	std::vector<RGBA> image;
	unsigned width = 0, height = 0, wrong = 0;
	cp.scanout_sync(image, width, height, ScanoutOptions());
	if (width != unsigned(WIDTH) || height < unsigned(LINES))
	{
		fprintf(stderr, "FAIL: the picture is %u x %u\n", width, height);
		return 1;
	}
	for (int y = 0; y < LINES; y++)
		for (int x = LEFT; x < RIGHT; x++)
		{
			const RGBA &got = image[y * width + x];
			const int channels[] = { got.r, got.g, got.b };
			for (int c = 0; c < 3; c++)
			{
				const int want = expected(rdram, rgba32, filter, x, y, c);
				if (channels[c] != want && wrong++ == 0)
					fprintf(stderr, "FAIL: %d-bit, filter %s, %s: x %d y %d channel %d is %d, not %d\n",
					        rgba32 ? 32 : 16, filter ? "on" : "off", smooth ? "ramp" : "noise", x, y, c, channels[c], want);
			}
		}
	printf("%d-bit, filter %s, %s: %u of %d values wrong\n", rgba32 ? 32 : 16, filter ? "on" : "off",
	       smooth ? "ramp" : "noise", wrong, LINES * (RIGHT - LEFT) * 3);
	return wrong;
}
} // namespace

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

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(rdram, 0, RDRAM_SIZE);
	unsigned wrong = 0;
	{
		CommandProcessor cp(device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, 0);
		if (!cp.device_is_supported())
		{
			printf("SKIP: the device is not supported.\n");
			return 77;
		}
		for (bool rgba32 : { false, true })
			for (bool filter : { false, true })
				for (bool smooth : { false, true })
					wrong += run(cp, rdram, rgba32, filter, smooth);
	}
	device.wait_idle();
	free(rdram);
	return wrong ? 1 : 0;
}
