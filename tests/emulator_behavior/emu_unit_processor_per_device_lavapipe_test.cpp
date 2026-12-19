// SPDX-License-Identifier: MIT
//
// One CommandProcessor per Vulkan device (rdp_device.hpp, at the constructor).
// Every command ring thread uses Granite thread index 0, so two processors on
// one device race in Granite's per-thread pools. The test build, like a debug
// build, refuses the second: it reports device_is_supported() false.
//
// Checked: the first processor on a device is supported; a second on the same
// device, while the first lives, is refused; a processor on another device is
// not affected; once the device's processors are gone, a new one there is
// supported again.
// Exit 0 on success, 1 on any failure, 77 without lavapipe.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

using namespace RDP;

namespace
{
constexpr size_t RDRAM_SIZE = 4 * 1024 * 1024;

unsigned failures = 0;

void check(bool ok, const std::string &what)
{
	if (!ok)
	{
		fprintf(stderr, "FAIL: %s\n", what.c_str());
		failures++;
	}
}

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

// A 1x processor with its own host RDRAM.
struct Processor
{
	explicit Processor(Vulkan::Device &device)
		: rdram(static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE)))
	{
		memset(rdram, 0, RDRAM_SIZE);
		cp.reset(new CommandProcessor(device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, 0));
	}
	~Processor()
	{
		cp.reset();
		free(rdram);
	}
	bool supported() const { return cp->device_is_supported(); }

	uint8_t *rdram;
	std::unique_ptr<CommandProcessor> cp;
};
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
	if (!Vulkan::Context::init_loader(nullptr))
	{
		printf("SKIP: no Vulkan loader.\n");
		return 77;
	}

	// Devices die before their contexts.
	Vulkan::Context contexts[2];
	Vulkan::Device devices[2];
	for (unsigned i = 0; i < 2; i++)
	{
		contexts[i].set_system_handles({});
		if (!contexts[i].init_instance_and_device(nullptr, 0, nullptr, 0))
		{
			printf("SKIP: lavapipe device creation failed.\n");
			return 77;
		}
		devices[i].set_context(contexts[i]);
	}

	{
		Processor first(devices[0]);
		if (!first.supported())
		{
			printf("SKIP: lavapipe does not support the renderer.\n");
			return 77;
		}
		{
			Processor second(devices[0]);
			check(!second.supported(), "a second processor on one device is not refused");
		}
		// The refused one is gone; the first still lives, so a new one is refused too.
		{
			Processor third(devices[0]);
			check(!third.supported(), "a processor beside a live one is not refused after a refusal");
		}
		Processor other(devices[1]);
		check(other.supported(), "a processor on another device is refused");
	}
	devices[0].wait_idle();
	devices[1].wait_idle();

	// The device's processors are gone: a new one there is supported.
	{
		Processor again(devices[0]);
		check(again.supported(), "a processor on a device whose processors are gone is refused");
	}

	printf("one processor per device: %u failures\n", failures);
	return failures ? 1 : 0;
}
