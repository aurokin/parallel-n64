// SPDX-License-Identifier: MIT
//
// The upscaling factor fit through a real CommandProcessor on lavapipe, whose
// maxStorageBufferRange is Vulkan's 128 MiB minimum:
// - 8x is lowered to 4x, with one warning that names the tile work list
//   and maxStorageBufferRange;
// - 4x with super-sampled readback is lowered to 2x (multisampled RDRAM);
// - 2x is kept and logs no warning.
// The renderer must be supported at the lowered factor, so its buffers were
// created at that size.
//
// This is the clamp without the test-only override. The renderer library the
// tests link is built with PARALLEL_RDP_TEST_UPSCALING_FIT_OVERRIDE (the 8x
// lavapipe tests set PARALLEL_RDP_TEST_UPSCALING_FIT=off to keep 8x), so this
// test clears that variable first, then checks that any other value of it still
// clamps, and that no run logs the override's line.
//
// Exit 77 (skip) without lavapipe, or when lavapipe reports another limit.
// The test never selects a hardware driver.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include "logging.hpp"
#include <cstdarg>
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

// Keeps the renderer's warnings; everything still goes to stderr.
struct WarningLog : Util::LoggingInterface
{
	std::vector<std::string> warnings;

	bool log(const char *tag, const char *fmt, va_list va) override
	{
		char line[1024];
		vsnprintf(line, sizeof(line), fmt, va);
		fprintf(stderr, "%s%s", tag, line);
		if (strcmp(tag, "[WARN]: ") == 0)
			warnings.emplace_back(line);
		return true;
	}
};

unsigned count_lines(const WarningLog &log, const char *prefix)
{
	unsigned count = 0;
	for (auto &line : log.warnings)
		if (line.rfind(prefix, 0) == 0)
			count++;
	return count;
}

void run(Vulkan::Device &device, uint8_t *rdram, const char *name, CommandProcessorFlags flags,
         unsigned expected_factor, const char *expected_line)
{
	WarningLog log;
	Util::set_thread_logging_interface(&log);
	{
		std::unique_ptr<CommandProcessor> cp(new CommandProcessor(device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, flags));
		if (!cp->device_is_supported())
			fail(std::string(name) + ": the renderer is not supported at the lowered factor");
		if (cp->get_scaling_factor() != expected_factor)
			fail(std::string(name) + ": factor " + std::to_string(cp->get_scaling_factor()) + ", expected " +
			     std::to_string(expected_factor));
	}
	Util::set_thread_logging_interface(nullptr);

	if (count_lines(log, "Upscaling fit overridden") != 0)
		fail(std::string(name) + ": the test-only fit override engaged");
	const unsigned lines = count_lines(log, "Upscaling lowered");
	if (!expected_line)
	{
		if (lines != 0)
			fail(std::string(name) + ": a factor that fits logged a fit line");
		return;
	}
	if (lines != 1)
		fail(std::string(name) + ": " + std::to_string(lines) + " fit lines, expected 1");
	bool found = false;
	for (auto &line : log.warnings)
		found = found || line == std::string(expected_line) + "\n";
	if (!found)
		fail(std::string(name) + ": no line \"" + expected_line + "\"");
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
	// The clamp as it ships: without the test-only override.
	unsetenv("PARALLEL_RDP_TEST_UPSCALING_FIT");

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
	const auto &limits = context.get_gpu_props().limits;
	printf("device %s, maxStorageBufferRange %u, maxImageDimension2D %u, maxMemoryAllocationSize %llu, "
	       "maxBufferSize %llu\n",
	       context.get_gpu_props().deviceName, limits.maxStorageBufferRange, limits.maxImageDimension2D,
	       static_cast<unsigned long long>(device.get_device_features().vk11_props.maxMemoryAllocationSize),
	       static_cast<unsigned long long>(device.get_device_features().vk13_props.maxBufferSize));
	if (limits.maxStorageBufferRange != 128u * 1024 * 1024)
	{
		printf("SKIP: this lavapipe reports maxStorageBufferRange %u, not 128 MiB.\n", limits.maxStorageBufferRange);
		return 77;
	}

	auto *rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
	memset(rdram, 0, RDRAM_SIZE);

	run(device, rdram, "8x", COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT, 4,
	    "Upscaling lowered from 8x to 4x: at 8x the tile-work-list needs 536870912 bytes, "
	    "above the device's maxStorageBufferRange (134217728).");
	run(device, rdram, "4x super-sampled",
	    COMMAND_PROCESSOR_FLAG_UPSCALING_4X_BIT | COMMAND_PROCESSOR_FLAG_SUPER_SAMPLED_READ_BACK_BIT, 2,
	    "Upscaling lowered from 4x to 2x: at 4x the multisampled-rdram needs 134479872 bytes, "
	    "above the device's maxStorageBufferRange (134217728).");
	run(device, rdram, "2x", COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT, 2, nullptr);

	// Only the exact value "off" overrides the fit; any other value clamps.
	setenv("PARALLEL_RDP_TEST_UPSCALING_FIT", "1", 1);
	run(device, rdram, "8x with the override variable not \"off\"", COMMAND_PROCESSOR_FLAG_UPSCALING_8X_BIT, 4,
	    "Upscaling lowered from 8x to 4x: at 8x the tile-work-list needs 536870912 bytes, "
	    "above the device's maxStorageBufferRange (134217728).");
	unsetenv("PARALLEL_RDP_TEST_UPSCALING_FIT");

	free(rdram);
	if (failures)
		return 1;
	printf("upscaling fit on lavapipe: all checks passed\n");
	return 0;
}
