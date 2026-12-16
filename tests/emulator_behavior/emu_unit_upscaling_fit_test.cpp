// SPDX-License-Identifier: MIT
//
// The upscaling factor fit (rdp_upscaling_fit.hpp) with synthetic device
// limits: the renderer's buffer sizes per factor, which factor each limit
// allows, the resource and limit the log line names, and that a factor that
// fits is never lowered.
#include <cstdint>
#include <cstdio>
#include <string>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_upscaling_fit.hpp"

using namespace RDP::detail;

namespace
{
unsigned failures;

void check(bool condition, const std::string &message)
{
	if (!condition)
	{
		fprintf(stderr, "FAIL: %s\n", message.c_str());
		failures++;
	}
}

constexpr uint64_t MiB = 1024 * 1024;
// Vulkan's required minimum for maxStorageBufferRange, and lavapipe's value.
constexpr uint64_t Lavapipe = 128 * MiB;
// RADV and ANV report 4 GiB - 1.
constexpr uint64_t FourGiB = 0xffffffffull;

// The core's command processor: 8 MiB RDRAM, 4 MiB hidden RDRAM.
UpscalingBufferInputs core_inputs(bool super_sampled_readback = false)
{
	UpscalingBufferInputs in;
	in.rdram_size = 8 * MiB;
	in.hidden_rdram_size = 4 * MiB;
	in.super_sampled_readback = super_sampled_readback;
	return in;
}

UpscalingDeviceLimits device(uint64_t storage_range, uint32_t image_dimension = 16384,
                             uint64_t allocation = 0, uint64_t buffer = 0)
{
	UpscalingDeviceLimits limits;
	limits.max_storage_buffer_range = storage_range;
	limits.max_image_dimension_2d = image_dimension;
	limits.max_memory_allocation_size = allocation;
	limits.max_buffer_size = buffer;
	return limits;
}

void check_fit(const char *name, unsigned requested, const UpscalingBufferInputs &in,
               const UpscalingDeviceLimits &limits, unsigned expected_factor, const char *expected_what = nullptr,
               UpscalingLimit expected_limit = UpscalingLimit::StorageBufferRange, uint64_t expected_need = 0)
{
	const auto fit = fit_upscaling_factor(requested, in, limits);
	const std::string tag = std::string(name) + ": ";
	check(fit.requested == requested, tag + "requested factor not kept");
	check(fit.factor == expected_factor,
	      tag + "factor " + std::to_string(fit.factor) + ", expected " + std::to_string(expected_factor));
	if (!expected_what)
	{
		check(!fit.reason, tag + "a factor that fits has a reason");
		check(describe_upscaling_fit(fit).empty(), tag + "a factor that fits is logged");
		return;
	}
	check(bool(fit.reason) && std::string(fit.reason.what) == expected_what,
	      tag + "reason names " + (fit.reason ? fit.reason.what : "nothing") + ", expected " + expected_what);
	check(fit.reason.limit == expected_limit, tag + "reason names the wrong limit");
	check(fit.reason.need == expected_need,
	      tag + "need " + std::to_string(fit.reason.need) + ", expected " + std::to_string(expected_need));
	// The fitted factor really fits, and the next one up does not.
	check(!first_upscaling_violation(fit.factor, in, limits) || fit.factor == 1, tag + "fitted factor does not fit");
	check(bool(first_upscaling_violation(fit.factor * 2, in, limits)), tag + "a larger factor would have fit");
}
}

int main()
{
	// Sizes as the renderer allocates them (the tile work list table in
	// docs/ISSUE_LOG.md: whole list 32 MiB per f^2, one binding 8 MiB per f^2).
	for (unsigned f : { 1u, 2u, 4u, 8u })
	{
		const auto sizes = scaled_buffer_sizes(f, core_inputs());
		const uint64_t f2 = uint64_t(f) * f;
		const std::string at = " at " + std::to_string(f) + "x";
		check(sizes.span_setups == 2 * MiB * f, "span-setups" + at);
		check(sizes.tile_binning == MiB / 2 * f2, "tile-binning-buffer" + at);
		check(sizes.tile_binning_coarse == MiB / 16 * f2, "tile-binning-buffer-coarse" + at);
		check(sizes.tile_work_list == 32 * MiB * f2, "tile-work-list" + at);
		check(sizes.tile_work_list_binding == 8 * MiB * f2, "tile-work-list binding" + at);
		check(sizes.per_tile_shaded_color == 8 * MiB * f2, "per-tile-shaded-color" + at);
		check(sizes.per_tile_shaded_mask == 2 * MiB * f2, "per-tile-shaded-coverage" + at);
		check(sizes.multisampled_rdram == 8 * MiB * f2, "multisampled-rdram" + at);
		check(sizes.multisampled_hidden_rdram == 4 * MiB * f2, "multisampled-hidden-rdram" + at);
		check(scaled_buffer_sizes(f, core_inputs(true)).multisampled_rdram == 8 * MiB * f2 + 256 * 1024,
		      "multisampled-rdram with super-sampled readback" + at);
	}

	// lavapipe (128 MiB): 8x lowers to 4x, where every binding is exactly
	// 128 MiB. The first resource over the limit is a work list binding.
	check_fit("lavapipe 8x", 8, core_inputs(), device(Lavapipe), 4, "tile-work-list",
	          UpscalingLimit::StorageBufferRange, 512 * MiB);
	for (unsigned f : { 1u, 2u, 4u })
		check_fit(("lavapipe " + std::to_string(f) + "x").c_str(), f, core_inputs(), device(Lavapipe), f);
	// Super-sampled readback puts the multisampled RDRAM 256 KiB over at 4x.
	check_fit("lavapipe 4x super-sampled", 4, core_inputs(true), device(Lavapipe), 2, "multisampled-rdram",
	          UpscalingLimit::StorageBufferRange, 128 * MiB + 256 * 1024);
	check_fit("lavapipe 8x super-sampled", 8, core_inputs(true), device(Lavapipe), 2, "tile-work-list",
	          UpscalingLimit::StorageBufferRange, 512 * MiB);
	// Without the per-tile buffers (ubershader), the multisampled RDRAM is first.
	UpscalingBufferInputs ubershader = core_inputs();
	ubershader.per_tile_buffers = false;
	check_fit("lavapipe 8x ubershader", 8, ubershader, device(Lavapipe), 4, "multisampled-rdram",
	          UpscalingLimit::StorageBufferRange, 512 * MiB);

	// 4 GiB (RADV, ANV): nothing is lowered, with or without the optional limits.
	for (unsigned f : { 1u, 2u, 4u, 8u })
	{
		const std::string name = "4 GiB " + std::to_string(f) + "x";
		check_fit(name.c_str(), f, core_inputs(), device(FourGiB), f);
		check_fit((name + " super-sampled").c_str(), f, core_inputs(f > 1), device(FourGiB), f);
		check_fit((name + " with allocation limits").c_str(), f, core_inputs(), device(FourGiB, 16384, FourGiB, FourGiB),
		          f);
	}

	// Each other limit lowers 8x on its own.
	check_fit("4096 image dimension", 8, core_inputs(), device(FourGiB, 4096), 4, "VI scanout image",
	          UpscalingLimit::ImageDimension2D, 8 * 640);
	check_fit("1 GiB allocations", 8, core_inputs(), device(FourGiB, 16384, 1024 * MiB), 4, "tile-work-list",
	          UpscalingLimit::MemoryAllocationSize, 2048 * MiB);
	check_fit("1 GiB buffers", 8, core_inputs(), device(FourGiB, 16384, 0, 1024 * MiB), 4, "tile-work-list",
	          UpscalingLimit::BufferSize, 2048 * MiB);

	// 1x is never lowered, even where nothing fits; a higher factor stops there.
	check_fit("tiny 1x", 1, core_inputs(), device(MiB), 1);
	{
		const auto fit = fit_upscaling_factor(8, core_inputs(), device(MiB));
		check(fit.factor == 1 && fit.reason, "tiny 8x: not lowered to 1x with a reason");
	}

	// The log line names the factors, the resource, its size and the limit.
	{
		const auto line = describe_upscaling_fit(fit_upscaling_factor(8, core_inputs(), device(Lavapipe)));
		const std::string expected = "Upscaling lowered from 8x to 4x: at 8x the tile-work-list needs 536870912 bytes, "
		                             "above the device's maxStorageBufferRange (134217728).";
		check(line == expected, "lavapipe 8x line is \"" + line + "\"");

		const auto image = describe_upscaling_fit(fit_upscaling_factor(8, core_inputs(), device(FourGiB, 4096)));
		check(image == "Upscaling lowered from 8x to 4x: at 8x the VI scanout image needs 5120 pixels, "
		               "above the device's maxImageDimension2D (4096).",
		      "image line is \"" + image + "\"");
	}

	if (failures)
		return 1;
	printf("upscaling fit: all checks passed\n");
	return 0;
}
