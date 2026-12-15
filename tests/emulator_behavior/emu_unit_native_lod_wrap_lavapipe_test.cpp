// SPDX-License-Identifier: MIT
//
// Native texture LOD where S or T crosses the 16-bit wrap inside a primitive,
// through the real renderer on lavapipe at 1x (native_lod_wrap_scene.hpp).
//
// The RDP takes LOD from the S/T difference between a pixel and its neighbour
// on the next pixel and the next line. The expectation here is that the
// difference is taken on the sign-extended 16-bit coordinates and not reduced
// back to 16 bits: the one pixel whose neighbour lies past the wrap sees a
// difference near 2^16, saturates to "distant" and takes the last mip level.
// That is the reference model's behaviour (the S/T delta is formed one bit
// wider than the coordinates and any overflow forces the maximum LOD); no
// hardware capture backs it yet. Away from the wrap the LOD is the band's own.
//
// Exit 77 (skip) when no lavapipe ICD is installed. The test never selects a
// hardware driver.
#include "native_lod_wrap_scene.hpp"
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <cstdio>
#include <cstdlib>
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

bool distant(const scene::RGBA8 &c)
{
	return c.r < 0x10 && c.g >= 0xf0 && c.b < 0x10;
}

const char *hex(const scene::RGBA8 &c)
{
	static char buf[4][8];
	static unsigned slot;
	char *s = buf[slot++ & 3];
	snprintf(s, 8, "%02x%02x%02x", c.r, c.g, c.b);
	return s;
}

// Middle row of a band, columns u0..u1, as R/G pairs.
void print_columns(const uint8_t *rdram, size_t index, unsigned v, unsigned u0, unsigned u1)
{
	printf("    row %u:", v);
	for (unsigned u = u0; u <= u1; u++)
	{
		const scene::RGBA8 c = scene::pixel(rdram, scene::BAND_X + u, scene::band_y(index) + v);
		printf(" u%u=%s", u, hex(c));
	}
	printf("\n");
}

void check(const uint8_t *rdram)
{
	const std::vector<scene::Band> bands = scene::bands();
	for (size_t i = 0; i < bands.size(); i++)
	{
		const scene::Band &b = bands[i];
		const scene::BandResult r = scene::analyse(rdram, i);
		const std::string name = b.name;
		printf("%s: %s\n  mode %s, %zu outliers\n", b.name, b.what, hex(r.mode), r.outliers.size());

		// The band's own LOD away from the wrap.
		const bool lodfrac = name == "s-wrap-lodfrac";
		const bool mode_ok = r.mode.b < 0x10 &&
		                     (lodfrac ? r.mode.g >= 0x70 && r.mode.g <= 0x90 : r.mode.r >= 0xf0 && r.mode.g < 0x10);
		if (!mode_ok)
			fail(name + ": the band's colour away from the wrap is not its LOD's");

		unsigned cols = 0, rows = 0, not_distant = 0;
		uint64_t col_mask = 0, row_mask = 0;
		for (const auto &o : r.outliers)
		{
			col_mask |= 1ull << o.u;
			row_mask |= 1ull << o.v;
			not_distant += !distant(o.c);
		}
		cols = unsigned(__builtin_popcountll(col_mask));
		rows = unsigned(__builtin_popcountll(row_mask));
		for (const auto &o : r.outliers)
			if (&o - r.outliers.data() < 4)
				printf("  outlier u=%u v=%u %s%s\n", o.u, o.v, hex(o.c), distant(o.c) ? " (distant)" : "");
		print_columns(rdram, i, scene::BAND_H / 2, 26, 37);

		bool ok;
		if (name == "control-no-wrap")
			ok = r.outliers.empty();
		else if (name == "t-wrap-rows")
			ok = rows == 1 && r.outliers.size() == scene::BAND_W && not_distant == 0;
		else
			ok = cols == 1 && r.outliers.size() == scene::BAND_H && not_distant == 0;
		printf("RESULT %-20s %s  outlier columns %u, rows %u, not distant %u\n", b.name, ok ? "pass" : "FAIL", cols,
		       rows, not_distant);
		if (!ok)
			fail(name + ": expected exactly one distant column (or row) where the coordinate wraps");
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
	scene::init_rdram(rdram);
	{
		std::unique_ptr<CommandProcessor> cp(new CommandProcessor(device, rdram, 0, scene::RDRAM_SIZE,
		                                                          scene::RDRAM_SIZE / 2, CommandProcessorFlags(0)));
		if (!cp->device_is_supported())
		{
			fail("lavapipe does not support the renderer");
			free(rdram);
			return 1;
		}
		for (const scene::Command &c : scene::commands())
			cp->enqueue_command(unsigned(c.size()), c.data());
		cp->wait_for_timeline(cp->signal_timeline());
		cp->idle();
		check(static_cast<const uint8_t *>(cp->begin_read_rdram()));
	}
	free(rdram);
	if (failures)
		return 1;
	printf("native LOD on lavapipe: one distant pixel per row (or column) where S or T wraps, as the reference\n");
	return 0;
}
