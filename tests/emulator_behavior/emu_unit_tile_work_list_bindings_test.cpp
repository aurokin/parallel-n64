#include <cstdint>
#include <cstdlib>
#include <iostream>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_data_structures.hpp"

// The binning shader's own work list addressing, compiled as C++.
using uint = unsigned;
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/shaders/work_list_binding.h"

using namespace RDP;

namespace
{
void check(bool condition, const char *message, unsigned factor)
{
	if (!condition)
	{
		std::cerr << "FAIL at " << factor << "x: " << message << '\n';
		std::exit(1);
	}
}

// Vulkan's required minimum for maxStorageBufferRange, and lavapipe's value.
constexpr uint64_t MinStorageBufferRange = uint64_t(1) << 27;
}

int main()
{
	if (WORK_LIST_BINDINGS != ImplementationConstants::WorkListBindings ||
	    WORK_LIST_STATES_PER_BINDING != ImplementationConstants::WorkListStatesPerBinding)
	{
		std::cerr << "FAIL: the shader and the host disagree on the work list bindings\n";
		return 1;
	}

	for (unsigned factor : { 1u, 2u, 4u, 8u })
	{
		// As the renderer sizes them (init_renderer, init_buffers).
		const uint32_t stride = factor * factor * Limits::MaxTileInstances;
		const uint64_t slice = sizeof(TileRasterWork) * uint64_t(stride);
		const uint64_t list_size = slice * Limits::MaxStaticRasterizationStates;
		const uint64_t shaded_color_size = sizeof(uint32_t) * uint64_t(stride) *
		                                   ImplementationConstants::TileWidth * ImplementationConstants::TileHeight;

		// The bindings tile the whole list: consecutive, no gap, no overlap.
		uint64_t end = 0;
		for (unsigned i = 0; i < ImplementationConstants::WorkListBindings; i++)
		{
			const auto range = tile_binning_work_list_range(i, slice);
			check(range.offset == end, "a work list binding does not start where the previous one ends", factor);
			check(range.size == shaded_color_size,
			      "a work list binding is not the size of the per-tile shaded colour buffer", factor);
			end = range.offset + range.size;
		}
		check(end == list_size, "the work list bindings do not end at the end of the list", factor);

		// Every binding fits the guaranteed limit wherever per-tile colour does (up to 4x).
		if (factor <= 4)
			check(tile_binning_work_list_range(0, slice).size <= MinStorageBufferRange,
			      "a work list binding exceeds the guaranteed maxStorageBufferRange", factor);

		// Every entry the shader can write keeps its byte offset in the buffer,
		// the one the rasterizer's slice for its state reads, and stays inside
		// its own binding. need_flush() keeps a flush's tile instances, and so
		// any one state's work offsets, below the stride.
		for (unsigned state = 0; state < Limits::MaxStaticRasterizationStates; state++)
		{
			for (uint32_t offset : { 0u, 1u, stride / 2, stride - 1 })
			{
				const unsigned binding = work_list_binding(state);
				check(binding < ImplementationConstants::WorkListBindings, "a state maps past the last binding",
				      factor);
				const auto range = tile_binning_work_list_range(binding, slice);
				const uint64_t element = work_list_element(state, offset, stride);
				check(element * sizeof(TileRasterWork) + sizeof(TileRasterWork) <= range.size,
				      "an entry lies outside its binding", factor);
				const uint64_t split_byte = range.offset + element * sizeof(TileRasterWork);
				const uint64_t whole_byte = (uint64_t(offset) + uint64_t(stride) * state) * sizeof(TileRasterWork);
				check(split_byte == whole_byte, "an entry moved from its offset in the whole list", factor);
				check(whole_byte >= state * slice && whole_byte < (state + 1) * slice,
				      "an entry left its state's rasterizer slice", factor);
			}
		}
	}

	std::cout << "tile work list bindings: ok\n";
	return 0;
}
