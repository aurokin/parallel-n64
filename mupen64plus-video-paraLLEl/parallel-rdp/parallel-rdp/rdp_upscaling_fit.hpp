// SPDX-License-Identifier: MIT
//
// The renderer's buffer sizes as a function of the upscaling factor, and the
// largest factor whose buffers and images fit a device's limits.
//
// Renderer::init_renderer allocates from scaled_buffer_sizes(), so the sizes
// checked here are the sizes allocated. A factor that fits is used unchanged.
// One that does not is lowered, by halving, to the largest that fits, and the
// renderer logs the limit the requested factor exceeded.

#pragma once

#include "rdp_common.hpp"
#include "rdp_data_structures.hpp"
#include <algorithm>
#include <stdint.h>
#include <stdio.h>
#include <string>

namespace RDP::detail
{
// Zero for an optional limit means the device does not report it, and it is
// not checked.
struct UpscalingDeviceLimits
{
	uint64_t max_storage_buffer_range = 0;
	uint32_t max_image_dimension_2d = 0;
	// VkPhysicalDeviceVulkan11Properties; filled on Vulkan 1.2 devices.
	uint64_t max_memory_allocation_size = 0;
	// VkPhysicalDeviceVulkan13Properties; filled on Vulkan 1.3 devices.
	uint64_t max_buffer_size = 0;
};

// What the buffer sizes depend on besides the factor.
struct UpscalingBufferInputs
{
	uint64_t rdram_size = 0;
	uint64_t hidden_rdram_size = 0;
	// The per-tile buffers and the tile work list exist unless the
	// ubershader is selected before init_buffers runs.
	bool per_tile_buffers = true;
	bool super_sampled_readback = false;
};

struct ScaledBufferSizes
{
	uint64_t span_setups;
	uint64_t tile_binning;        // also per-tile-offsets
	uint64_t tile_binning_coarse;
	uint64_t tile_work_list;      // the allocation
	uint64_t tile_work_list_binding; // one of the binning shader's ranges
	uint64_t per_tile_shaded_color; // also per-tile-shaded-depth
	uint64_t per_tile_shaded_mask;  // per-tile-shaded-coverage and -shaded-alpha
	uint64_t multisampled_rdram;
	uint64_t multisampled_hidden_rdram;
};

inline ScaledBufferSizes scaled_buffer_sizes(unsigned factor, const UpscalingBufferInputs &in)
{
	const uint64_t f = factor;
	const uint64_t tiles = (f * Limits::MaxWidth / ImplementationConstants::TileWidth) *
	                       (f * Limits::MaxHeight / ImplementationConstants::TileHeight);
	const uint64_t tile_instances = f * f * Limits::MaxTileInstances;
	const uint64_t tile_pixels = tile_instances * ImplementationConstants::TileWidth *
	                             ImplementationConstants::TileHeight;
	const uint64_t work_list_slice = sizeof(TileRasterWork) * tile_instances;

	ScaledBufferSizes sizes = {};
	sizes.span_setups = f * Limits::MaxSpanSetups * sizeof(SpanSetup);
	sizes.tile_binning = sizeof(uint32_t) * (Limits::MaxPrimitives / 32) * tiles;
	sizes.tile_binning_coarse = sizeof(uint32_t) * tiles;
	sizes.tile_work_list = work_list_slice * Limits::MaxStaticRasterizationStates;
	sizes.tile_work_list_binding = tile_binning_work_list_range(0, work_list_slice).size;
	sizes.per_tile_shaded_color = sizeof(uint32_t) * tile_pixels;
	sizes.per_tile_shaded_mask = sizeof(uint8_t) * tile_pixels;
	// Super-sampled readback carries 2 bits per native pixel after the samples.
	sizes.multisampled_rdram = in.rdram_size * f * f +
	                           (in.super_sampled_readback ? 2ull * Limits::MaxWidth * Limits::MaxHeight / 8 : 0);
	sizes.multisampled_hidden_rdram = in.hidden_rdram_size * f * f;
	return sizes;
}

enum class UpscalingLimit
{
	StorageBufferRange,
	ImageDimension2D,
	MemoryAllocationSize,
	BufferSize,
};

inline const char *upscaling_limit_name(UpscalingLimit limit)
{
	switch (limit)
	{
	case UpscalingLimit::StorageBufferRange:
		return "maxStorageBufferRange";
	case UpscalingLimit::ImageDimension2D:
		return "maxImageDimension2D";
	case UpscalingLimit::MemoryAllocationSize:
		return "maxMemoryAllocationSize";
	case UpscalingLimit::BufferSize:
		return "maxBufferSize";
	}
	return "?";
}

// One resource that does not fit. `what` is null when everything fits.
struct UpscalingViolation
{
	const char *what = nullptr;
	UpscalingLimit limit = UpscalingLimit::StorageBufferRange;
	uint64_t need = 0;
	uint64_t have = 0;

	explicit operator bool() const { return what != nullptr; }
};

// The first resource at `factor` that exceeds a limit, in allocation order.
//
// Storage buffers are checked twice: the range each is bound with against
// maxStorageBufferRange (the whole buffer, except the tile work list, which
// binning binds as four ranges and the rasterizer as one smaller slice), and
// the whole allocation against maxMemoryAllocationSize and maxBufferSize.
// The image is the VI's scaled scanout target, the largest image whose size
// depends only on the factor.
inline UpscalingViolation first_upscaling_violation(unsigned factor, const UpscalingBufferInputs &in,
                                                    const UpscalingDeviceLimits &limits)
{
	const auto sizes = scaled_buffer_sizes(factor, in);
	UpscalingViolation violation;

	const auto exceeds = [&](const char *what, UpscalingLimit limit, uint64_t need, uint64_t have) {
		if (violation || have == 0 || need <= have)
			return;
		violation.what = what;
		violation.limit = limit;
		violation.need = need;
		violation.have = have;
	};
	const auto buffer = [&](const char *what, uint64_t bound_range, uint64_t size) {
		exceeds(what, UpscalingLimit::StorageBufferRange, bound_range, limits.max_storage_buffer_range);
		exceeds(what, UpscalingLimit::MemoryAllocationSize, size, limits.max_memory_allocation_size);
		exceeds(what, UpscalingLimit::BufferSize, size, limits.max_buffer_size);
	};

	buffer("span-setups", sizes.span_setups, sizes.span_setups);
	buffer("tile-binning-buffer", sizes.tile_binning, sizes.tile_binning);
	buffer("tile-binning-buffer-coarse", sizes.tile_binning_coarse, sizes.tile_binning_coarse);
	if (in.per_tile_buffers)
	{
		buffer("per-tile-offsets", sizes.tile_binning, sizes.tile_binning);
		buffer("tile-work-list", sizes.tile_work_list_binding, sizes.tile_work_list);
		buffer("per-tile-shaded-color", sizes.per_tile_shaded_color, sizes.per_tile_shaded_color);
		buffer("per-tile-shaded-coverage", sizes.per_tile_shaded_mask, sizes.per_tile_shaded_mask);
	}
	if (factor > 1)
	{
		buffer("multisampled-rdram", sizes.multisampled_rdram, sizes.multisampled_rdram);
		buffer("multisampled-hidden-rdram", sizes.multisampled_hidden_rdram, sizes.multisampled_hidden_rdram);
	}

	const uint64_t vi_extent = uint64_t(factor) * std::max<uint64_t>(VI_SCANOUT_WIDTH, VI_V_RES_MAX);
	exceeds("VI scanout image", UpscalingLimit::ImageDimension2D, vi_extent, limits.max_image_dimension_2d);
	return violation;
}

struct UpscalingFit
{
	unsigned requested = 1;
	unsigned factor = 1;
	// Why the requested factor was lowered; empty when it fits.
	UpscalingViolation reason;
};

// The requested factor if it fits, else the largest power-of-two factor below
// it that does. 1x is never lowered further: it is the native renderer.
inline UpscalingFit fit_upscaling_factor(unsigned requested, const UpscalingBufferInputs &in,
                                         const UpscalingDeviceLimits &limits)
{
	UpscalingFit fit;
	fit.requested = requested;
	fit.factor = requested;
	if (requested <= 1)
		return fit;

	fit.reason = first_upscaling_violation(requested, in, limits);
	if (!fit.reason)
		return fit;

	fit.factor = 1;
	for (unsigned factor = requested / 2; factor > 1; factor /= 2)
	{
		if (!first_upscaling_violation(factor, in, limits))
		{
			fit.factor = factor;
			break;
		}
	}
	return fit;
}

// The log line for a lowered factor, naming the limit. Empty when the
// requested factor fits.
inline std::string describe_upscaling_fit(const UpscalingFit &fit)
{
	if (!fit.reason)
		return {};
	const bool pixels = fit.reason.limit == UpscalingLimit::ImageDimension2D;
	char line[320];
	snprintf(line, sizeof(line),
	         "Upscaling lowered from %ux to %ux: at %ux the %s needs %llu %s, above the device's %s (%llu).",
	         fit.requested, fit.factor, fit.requested, fit.reason.what,
	         static_cast<unsigned long long>(fit.reason.need), pixels ? "pixels" : "bytes",
	         upscaling_limit_name(fit.reason.limit), static_cast<unsigned long long>(fit.reason.have));
	return line;
}
}
