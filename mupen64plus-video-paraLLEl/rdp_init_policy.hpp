#ifndef PARALLEL_RDP_INIT_POLICY_HPP
#define PARALLEL_RDP_INIT_POLICY_HPP

#include <cstddef>
#include <cstdint>

#include "rdp_device_capability_policy.hpp"

namespace RDP
{
namespace detail
{
// What the player reads when there is no renderer. RetroArch's plain text shows
// 32 characters in a 640 pixel window and cuts off the rest, so the reason comes
// first; 62 fit in its usual window.
constexpr const char *NoPictureVulkan = "Vulkan did not start: no picture. Update the graphics driver.";
constexpr const char *NoPictureVulkan11 = "Graphics lack Vulkan 1.1: no picture. Update the driver.";
constexpr const char *NoPictureMemory = "Too little free video memory: no picture.";

inline const char *no_picture_message(DeviceSupportRequirement missing)
{
	switch (missing)
	{
	case DeviceSupportRequirement::MissingStorage16Bit:
		return "Graphics lack 16-bit storage: no picture. Update the driver.";
	case DeviceSupportRequirement::MissingStorage8Bit:
		return "Graphics lack 8-bit storage: no picture. Update the driver.";
	case DeviceSupportRequirement::TooFewStorageBuffers:
		return "Graphics lack storage buffers: no picture.";
	default:
		return NoPictureVulkan;
	}
}

struct SyncFrameCounts
{
	unsigned num_frames = 0;
	unsigned num_sync_frames = 0;
};

// Which thread processes accepted RDP commands. The worker thread overlaps
// command processing with emulation, but a group of commands that finds it
// asleep pays a thread wake; on the emulation thread they are processed
// inside the DPC_END write that delivers them. Either way the RDRAM results
// are the same; only the host's timing differs.
enum class CommandThread
{
	Worker,
	Emulation
};

struct CommandThreadChoice
{
	CommandThread thread;
	const char *reason; // why the emulation thread, for the log; null for the worker
};

// `emulation_requested` is the core option. Hi-res keying under the RDRAM
// guard must run on the emulation thread whatever the option says: it reads
// RDRAM while processing a draw, and only there does that read happen at
// acceptance, which the guard orders every other access against.
inline CommandThreadChoice choose_command_thread(bool emulation_requested, bool hires_keying_inline)
{
	if (hires_keying_inline)
		return { CommandThread::Emulation, "hi-res keying under the RDRAM guard" };
	if (emulation_requested)
		return { CommandThread::Emulation, "the RDP command processing option" };
	return { CommandThread::Worker, nullptr };
}

// What the upscaling option's "auto" looks at: the kind of device and its
// largest device-local heap.
enum class GpuKind
{
	Discrete,
	Integrated,
	Software,
	Other
};

// The factor "auto" stands for. 4x where a graphics card with memory of its
// own runs it with room to spare; 2x on integrated graphics (a 2-CU one does
// not hold full speed at 4x), on small cards and on anything unknown; 1x on a
// software renderer, which cannot spare the work. The user's explicit factor
// never comes here.
inline unsigned choose_auto_upscaling(GpuKind kind, uint64_t device_local_bytes)
{
	switch (kind)
	{
	case GpuKind::Software:
		return 1;
	case GpuKind::Discrete:
		// Cards sold as 4 GB report slightly less.
		return device_local_bytes >= uint64_t(3584) * 1024 * 1024 ? 4 : 2;
	default:
		return 2;
	}
}

// A context whose device request failed stays without a device.
inline bool init_prerequisites_met(const void *context_ptr, bool has_device, const void *vulkan_ptr)
{
	return context_ptr != nullptr && has_device && vulkan_ptr != nullptr;
}

inline SyncFrameCounts compute_sync_frame_counts(unsigned mask)
{
	SyncFrameCounts counts = {};
	for (unsigned i = 0; i < 32; i++)
	{
		if (mask & (1u << i))
		{
			counts.num_frames = i + 1;
			counts.num_sync_frames++;
		}
	}
	return counts;
}

struct HostMemoryImportPlan
{
	uintptr_t aligned_rdram = 0;
	uintptr_t offset = 0;
};

inline HostMemoryImportPlan plan_host_memory_import(uintptr_t rdram_ptr,
                                                    bool supports_external_memory_host,
                                                    size_t min_alignment)
{
	HostMemoryImportPlan plan = {};
	plan.aligned_rdram = rdram_ptr;

	if (!supports_external_memory_host)
		return plan;

	if (min_alignment == 0)
		return plan;

	// Vulkan implementations should expose power-of-two alignments, but keep this robust.
	if ((min_alignment & (min_alignment - 1)) == 0)
		plan.offset = rdram_ptr & (uintptr_t(min_alignment) - 1);
	else
		plan.offset = rdram_ptr % uintptr_t(min_alignment);

	plan.aligned_rdram -= plan.offset;
	return plan;
}

template <typename FrontendPtr>
inline bool ensure_frontend_device_supported(FrontendPtr &frontend)
{
	if (!frontend)
		return false;
	if (!frontend->device_is_supported())
	{
		frontend.reset();
		return false;
	}
	return true;
}

template <typename BeginTs, typename EndTs, typename RetroImageHandles, typename RetroImages,
          typename FrontendPtr, typename DevicePtr, typename ContextPtr>
inline void clear_deinit_state(BeginTs &begin_ts,
                               EndTs &end_ts,
                               RetroImageHandles &retro_image_handles,
                               RetroImages &retro_images,
                               FrontendPtr &frontend,
                               DevicePtr &device,
                               ContextPtr &context)
{
	begin_ts.reset();
	end_ts.reset();
	retro_image_handles.clear();
	retro_images.clear();
	frontend.reset();
	device.reset();
	context.reset();
}
}
}

#endif
