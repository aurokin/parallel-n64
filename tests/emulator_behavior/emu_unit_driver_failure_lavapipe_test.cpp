// SPDX-License-Identifier: MIT
//
// The renderer on a driver that fails, on lavapipe with wrapped functions:
//  - device memory runs out at any allocation of the set-up: the processor
//    reports out_of_memory() and goes away cleanly;
//  - no image can be had while a frame is scanned out, at any of its stages:
//    the scanout returns, with or without an image;
//  - no buffer can be had for one scanout: its black image is not the answer
//    to the next one of the same picture;
//  - no memory can be had at all while the game draws: the frames are wrong,
//    and right again once there is some;
//  - the block that is kept for that time does not stay in use after it;
//  - the driver refuses a submission: a wait for the work after it returns,
//    with timeline semaphores and with fences.
// Exit 0 on success, 1 on any failure, 77 without lavapipe.
#include "rdp_device.hpp"
#include "context.hpp"
#include "device.hpp"
#include "buffer_pool.hpp"
#include <atomic>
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
constexpr size_t RDRAM_SIZE = 4 * 1024 * 1024;
constexpr int NEVER = 1 << 30;

unsigned failures = 0;

void check(bool ok, const std::string &what)
{
	if (!ok)
	{
		fprintf(stderr, "FAIL: %s\n", what.c_str());
		failures++;
	}
}

// How many calls still reach the driver.
std::atomic_int allocations{NEVER}, images{NEVER}, buffers{NEVER}, submissions{NEVER};
std::atomic_uint refused{0};
int refusals = 1;
bool hide_timeline_semaphores = false;
PFN_vkGetInstanceProcAddr real_instance_proc_addr;
PFN_vkGetDeviceProcAddr real_device_proc_addr;
PFN_vkAllocateMemory real_allocate;
PFN_vkCreateImage real_create_image;
PFN_vkCreateBuffer real_create_buffer;
PFN_vkQueueSubmit2 real_submit;
PFN_vkGetPhysicalDeviceFeatures2 real_features;

VKAPI_ATTR VkResult VKAPI_CALL allocate(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory)
{
	return allocations-- > 0 ? real_allocate(device, info, callbacks, memory) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

VKAPI_ATTR VkResult VKAPI_CALL create_image(VkDevice device, const VkImageCreateInfo *info, const VkAllocationCallbacks *callbacks, VkImage *image)
{
	return images-- > 0 ? real_create_image(device, info, callbacks, image) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

VKAPI_ATTR VkResult VKAPI_CALL create_buffer(VkDevice device, const VkBufferCreateInfo *info, const VkAllocationCallbacks *callbacks, VkBuffer *buffer)
{
	return buffers-- > 0 ? real_create_buffer(device, info, callbacks, buffer) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

VKAPI_ATTR VkResult VKAPI_CALL submit(VkQueue queue, uint32_t count, const VkSubmitInfo2 *infos, VkFence fence)
{
	// So many refusals, then the driver goes on.
	const int left = submissions--;
	if (left <= 0 && left > -refusals)
	{
		refused++;
		return VK_ERROR_OUT_OF_DEVICE_MEMORY;
	}
	return real_submit(queue, count, infos, fence);
}

VKAPI_ATTR void VKAPI_CALL get_features(VkPhysicalDevice gpu, VkPhysicalDeviceFeatures2 *features)
{
	real_features(gpu, features);
	if (hide_timeline_semaphores)
		for (auto *s = reinterpret_cast<VkBaseOutStructure *>(features); s; s = s->pNext)
			if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
				reinterpret_cast<VkPhysicalDeviceVulkan12Features *>(s)->timelineSemaphore = VK_FALSE;
}

template <typename Function>
PFN_vkVoidFunction wrap(PFN_vkVoidFunction driver, Function &real, Function own)
{
	real = reinterpret_cast<Function>(driver);
	return driver ? reinterpret_cast<PFN_vkVoidFunction>(own) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_proc_addr(VkDevice device, const char *name)
{
	const auto function = real_device_proc_addr(device, name);
	if (!strcmp(name, "vkAllocateMemory"))
		return wrap(function, real_allocate, &allocate);
	if (!strcmp(name, "vkCreateImage"))
		return wrap(function, real_create_image, &create_image);
	if (!strcmp(name, "vkCreateBuffer"))
		return wrap(function, real_create_buffer, &create_buffer);
	if (!strcmp(name, "vkQueueSubmit2"))
		return wrap(function, real_submit, &submit);
	return function;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instance_proc_addr(VkInstance instance, const char *name)
{
	const auto function = real_instance_proc_addr(instance, name);
	if (!strcmp(name, "vkGetPhysicalDeviceFeatures2") || !strcmp(name, "vkGetPhysicalDeviceFeatures2KHR"))
		return function ? wrap(function, real_features, &get_features) : nullptr;
	return strcmp(name, "vkGetDeviceProcAddr") ? function : wrap(function, real_device_proc_addr, &device_proc_addr);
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

// A device of its own per case: Granite keeps freed memory for later use.
struct Rig
{
	Vulkan::Context context;
	Vulkan::Device device;
	uint8_t *rdram = nullptr;
	std::unique_ptr<CommandProcessor> cp;

	bool init_device()
	{
		context.set_system_handles({});
		if (!context.init_instance_and_device(nullptr, 0, nullptr, 0))
			return false;
		device.set_context(context);
		rdram = static_cast<uint8_t *>(aligned_alloc(64 * 1024, RDRAM_SIZE));
		memset(rdram, 0, RDRAM_SIZE);
		return true;
	}

	void init_processor(CommandProcessorFlags flags)
	{
		cp.reset(new CommandProcessor(device, rdram, 0, RDRAM_SIZE, RDRAM_SIZE / 2, flags));
	}

	~Rig()
	{
		cp.reset();
		// The last scanout may still read RDRAM; the processor does not wait for it.
		device.wait_idle();
		free(rdram);
	}

	void draw()
	{
		static const std::vector<uint32_t> commands[] = {
			{ 0x3f10013fu, 0x100000u }, // SetColorImage: RGBA16, 320 wide
			{ 0x2d000000u, 0x005003c0u }, // SetScissor: 320x240
			{ 0x2f300000u, 0u }, // SetOtherModes: fill
			{ 0x37000000u, 0xf801f801u }, // SetFillColor
			{ 0x364fc3bcu, 0u }, // FillRectangle
			{ 0x29000000u, 0u }, // SyncFull
		};
		for (const auto &words : commands)
			cp->enqueue_command(unsigned(words.size()), words.data());
	}

	Vulkan::ImageHandle scanout()
	{
		static const uint32_t registers[unsigned(VIRegister::Count)] = {
			0x3112, 0x100280, 320, 2, 0, 0x03e52239, 0x20d, 0xc15, 0x0c150c15, 0x006c02ec, 0x002501ff, 0x000e0204, 0x200, 0x400,
		};
		for (unsigned i = 0; i < unsigned(VIRegister::Count); i++)
			cp->set_vi_register(VIRegister(i), registers[i]);
		ScanoutOptions options;
		options.persist_frame_on_invalid_input = true;
		options.blend_previous_frame = true;
		return cp->scanout(options);
	}
};

void test_memory_runs_out_in_setup(CommandProcessorFlags flags, const std::string &scale)
{
	// Until one set-up gets all it asks for.
	for (int available = 0; available < 200; available++)
	{
		Rig rig;
		if (!rig.init_device())
			return check(false, "no second device");
		allocations = available;
		rig.init_processor(flags);
		const bool all = allocations >= 0;
		allocations = NEVER;
		check(rig.cp->device_is_supported() || rig.cp->out_of_memory(), scale + ": a set-up without memory does not say so");
		if (all)
		{
			check(available > 0 && rig.cp->device_is_supported(), scale + ": a set-up with enough memory fails");
			return;
		}
		// With host memory import refused, RDRAM is copied instead, and that is fine.
		if (rig.cp->device_is_supported())
		{
			rig.draw();
			check(bool(rig.scanout()), scale + ": no picture after a set-up that worked");
		}
	}
	check(false, scale + ": the set-up never got enough memory");
}

void test_no_image_for_a_frame()
{
	Rig rig;
	if (!rig.init_device())
		return check(false, "no second device");
	rig.init_processor(0);
	rig.draw();
	images = NEVER;
	check(bool(rig.scanout()), "no picture on a working driver");
	const int per_frame = NEVER - images;
	for (int available = 0; available < per_frame; available++)
	{
		rig.draw();
		images = available;
		rig.scanout();
		images = NEVER;
		rig.draw();
		check(bool(rig.scanout()), "no picture after a frame without memory for one");
	}
	check(per_frame >= 3, "the scanout's stages were not reached");
}

void test_no_buffer_for_a_frame()
{
	Rig rig;
	if (!rig.init_device())
		return check(false, "no second device");
	rig.init_processor(0);
	const auto draw_and_wait = [&]() {
		rig.draw();
		rig.cp->wait_for_timeline(rig.cp->signal_timeline());
	};
	draw_and_wait();
	// The second scanout of a picture keeps a copy of it, the third is reused.
	for (unsigned i = 0; i < 3; i++)
		rig.scanout();
	check(rig.cp->get_statistics().reused_scanouts > 0, "an unchanged picture is not reused");

	draw_and_wait();
	buffers = 0;
	rig.scanout();
	check(buffers < 0, "the scanout asked for no buffer");
	buffers = NEVER;
	const auto reused = rig.cp->get_statistics().reused_scanouts;
	rig.scanout();
	check(rig.cp->get_statistics().reused_scanouts == reused, "a scanout without a buffer is reused");
	// The image after that one was blended with it, the next is the first to stay.
	rig.scanout();
	rig.scanout();
	check(rig.cp->get_statistics().reused_scanouts > reused, "an unchanged picture is not reused any more");
}

// Every command buffer takes a block for its constants, and they come back
// only with the next frame context: without memory the reserved one serves all.
void test_no_memory_while_drawing()
{
	Rig rig;
	if (!rig.init_device())
		return check(false, "no second device");
	rig.init_processor(0);
	rig.draw();
	check(bool(rig.scanout()), "no picture on a working driver");
	std::vector<uint8_t> hidden(RDRAM_SIZE / 2 / 4);
	allocations = buffers = 0;
	for (unsigned frame = 0; frame < 40; frame++)
	{
		rig.draw();
		rig.cp->wait_for_timeline(rig.cp->signal_timeline());
	}
	rig.scanout();
	rig.cp->save_hidden_rdram(hidden.data(), RDRAM_SIZE / 2);
	rig.cp->load_hidden_rdram(hidden.data(), hidden.size());
	allocations = buffers = NEVER;
	rig.cp->begin_frame_context();
	rig.draw();
	check(bool(rig.scanout()), "no picture once there is memory again");
}

void test_reserved_block_is_not_recycled()
{
	Rig rig;
	if (!rig.init_device())
		return check(false, "no second device");
	Vulkan::BufferPool pool;
	pool.init(&rig.device, 64 * 1024, 256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
	pool.set_max_retained_blocks(4);
	check(pool.reserve(), "no block to reserve");

	buffers = 0;
	auto first = pool.request_block(1024), second = pool.request_block(1024);
	buffers = NEVER;
	check(first.is_mapped() && second.is_mapped(), "no block without memory");
	pool.recycle_block(first);
	pool.recycle_block(second);

	first = pool.request_block(1024);
	second = pool.request_block(1024);
	check(&first.get_buffer() != &second.get_buffer(), "two blocks share a buffer once there is memory again");
	first = second = {};
	pool.release_reserve();
	pool.reset();
}

void test_refused_submission(bool timeline_semaphores, int in_a_row)
{
	refusals = in_a_row;
	hide_timeline_semaphores = !timeline_semaphores;
	for (int accepted = 0; accepted < 4; accepted++)
	{
		Rig rig;
		if (!rig.init_device())
			return check(false, "no second device");
		check(bool(rig.device.get_device_features().vk12_features.timelineSemaphore) == timeline_semaphores,
		      "timeline semaphores are not as asked for");
		rig.init_processor(0);
		rig.draw();
		rig.cp->wait_for_timeline(rig.cp->signal_timeline());

		const unsigned before = refused;
		submissions = accepted;
		for (unsigned frame = 0; frame < 4; frame++)
		{
			rig.draw();
			// Never returns if the refused submission is still waited for.
			rig.cp->wait_for_timeline(rig.cp->signal_timeline());
			rig.scanout();
			rig.cp->begin_frame_context();
		}
		submissions = NEVER;
		check(refused == before + unsigned(in_a_row), "another number of submissions was refused");
	}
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
	if (!Vulkan::Context::init_loader(nullptr))
	{
		printf("SKIP: no Vulkan loader.\n");
		return 77;
	}
	real_instance_proc_addr = Vulkan::Context::get_instance_proc_addr();
	Vulkan::Context::init_loader(&instance_proc_addr);
	{
		Rig rig;
		if (!rig.init_device())
		{
			printf("SKIP: lavapipe device creation failed.\n");
			return 77;
		}
		rig.init_processor(0);
		if (!rig.cp->device_is_supported() || !real_submit || !real_allocate)
		{
			printf("SKIP: lavapipe does not support the renderer.\n");
			return 77;
		}
	}

	test_memory_runs_out_in_setup(0, "1x");
	test_memory_runs_out_in_setup(COMMAND_PROCESSOR_FLAG_UPSCALING_2X_BIT, "2x");
	test_no_image_for_a_frame();
	test_no_buffer_for_a_frame();
	test_no_memory_while_drawing();
	test_reserved_block_is_not_recycled();
	alarm(60);
	test_refused_submission(true, 1);
	test_refused_submission(false, 1);
	// Refused without its commands, too: the host signals the timeline.
	test_refused_submission(true, 2);

	printf("driver failures: %u failures\n", failures);
	return failures ? 1 : 0;
}
