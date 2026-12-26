#include <algorithm>
#include <cstdlib>
#include <vector>
#include <iostream>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_pass_policy.hpp"

// The shader's own decoder for the filter specialization, compiled as C++.
using uint = unsigned;
static int findMSB(uint v)
{
	int bit = -1;
	for (; v; v >>= 1)
		bit++;
	return bit;
}
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/shaders/hires_mip_filter.h"

using RDP::detail::needs_presented_pass;
using RDP::detail::pass_samples_replacements;

namespace
{
void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

// Whether the pass that writes RDRAM samples replacements for one configuration.
bool native_pass_replaces(unsigned upscaling, bool attached)
{
	return pass_samples_replacements(false, needs_presented_pass(upscaling, attached));
}

// Apply the exact transfer commands to bytes, with a nonzero host import
// offset and a guard after RDRAM (the incoherent path stores a mask there).
using Bytes = std::vector<uint8_t>;
struct CopyCommands
{
	bool ready = false;
	unsigned copies = 0;
	void copy_buffer(Bytes &dst, size_t dst_offset, const Bytes &src, size_t src_offset, size_t size)
	{
		check(ready == (copies != 0), "reference write precedes all plane reads");
		check(src_offset + size <= src.size() && dst_offset + size <= dst.size(), "copy stays in bounds");
		std::copy_n(src.begin() + src_offset, size, dst.begin() + dst_offset);
		copies++;
	}
};

void check_disable_presentation()
{
	using Action = RDP::detail::HiresPresentationAction;
	using RDP::detail::hires_presentation_action;
	check(hires_presentation_action(1, false, true) == Action::Allocate, "1x allocates its presented pass");
	check(hires_presentation_action(1, true, false) == Action::Release, "1x drops the replaced image");
	for (unsigned scale : { 2u, 4u, 8u })
	{
		check(hires_presentation_action(scale, false, true) == Action::Keep,
		      "upscaled attach allocates no second domain");
		check(hires_presentation_action(scale, true, true) == Action::Keep,
		      "attached frames require no history work");
		check(hires_presentation_action(scale, true, false) == Action::Reseed,
		      "upscaled disable must refresh retained buffers");
		check(hires_presentation_action(scale, false, false) == Action::Keep,
		      "repeated disable leaves native detail intact");

		const Bytes native = { 91, 92, 93, 94, 0, 0, 0, 0, 11, 12, 13, 14, 95, 96, 97, 98 };
		const Bytes hidden = { 1, 2, 3, 0 };
		const Bytes expected(native.begin() + 4, native.begin() + 12);
		// The first word already equals native. A normal changed-word sync
		// would leave the replacement sentinel there indefinitely.
		Bytes reference = { 0, 0, 0, 0, 9, 9, 9, 9 };
		Bytes color_depth(expected.size() * scale * scale, 0xfe);
		Bytes coverage(hidden.size() * scale * scale, 0xfd);
		CopyCommands commands;
		RDP::detail::reseed_upscaled_planes(commands, scale, native, 4, expected.size(), hidden, hidden.size(),
		                                    reference, color_depth, coverage, [&]() { commands.ready = true; });
		check(reference == expected, "reference contains exactly native RDRAM");
		for (unsigned sample = 0; sample < scale * scale; sample++)
		{
			check(std::equal(expected.begin(), expected.end(), color_depth.begin() + sample * expected.size()),
			      "no replaced color or depth survives without a redraw");
			check(std::equal(hidden.begin(), hidden.end(), coverage.begin() + sample * hidden.size()),
			      "every sample has native coverage");
		}
	}
}
}

// The renderer folds the filter mode into specialized replacement pipelines;
// the shader must read back the same mode, and a pipeline without the bits
// (the generic one, compiled once per attach) must follow the frame's mode.
static void check_filter_specialization()
{
	using RDP::detail::hires_filter_specialization;
	// Dither, texture size and format share the constant below bit 24.
	const uint32_t state_bits[] = { 0u, 0x04030fu, 0xffffffu };
	for (unsigned mode = 0; mode <= 2; mode++)
	{
		check((hires_filter_specialization(mode) & 0xffffffu) == 0, "filter bits leave dither, size and format alone");
		for (uint32_t bits : state_bits)
			for (unsigned frame = 0; frame <= 2; frame++)
				check(hires_filter_select(int(bits | hires_filter_specialization(mode)), frame) == mode,
				      "a specialized pipeline samples with the mode it was built for");
	}
	for (uint32_t bits : state_bits)
		for (unsigned frame = 0; frame <= 2; frame++)
			check(hires_filter_select(int(bits), frame) == frame, "the generic pipeline follows the frame's mode");
}

int main()
{
	// ADR-0020: with a pack attached, RDRAM matches feature-off at every factor,
	// the default 1x included, and the presented pass still replaces.
	for (unsigned upscaling : { 1u, 2u, 4u, 8u })
	{
		check(needs_presented_pass(upscaling, true), "an attached pack must get a separate presented pass");
		check(!native_pass_replaces(upscaling, true), "the RDRAM pass must render the game's own textures");
		check(pass_samples_replacements(true, true), "the presented pass must replace");
	}

	// Feature-off at 1x keeps the single upstream pass.
	check(!needs_presented_pass(1, false), "1x without a pack must not add a pass");
	check(needs_presented_pass(4, false), "upscaling always has a presented pass");
	using namespace RDP;
	using detail::draw_needs_replacement;
	TileInfo tiles[Limits::MaxNumTiles] = {};
	const TileReplacementMeta resident = { 16, 16, 64, 64, 2 };
	tiles[0].replacement = resident;
	const auto first = RASTERIZATION_USES_TEXEL0_BIT;
	const auto second = RASTERIZATION_USES_TEXEL1_BIT;
	const auto pipelined = RASTERIZATION_USES_PIPELINED_TEXEL1_BIT;
	check(!draw_needs_replacement(0, RASTERIZATION_FILL_BIT | first, tiles), "fill ignores textures");
	check(draw_needs_replacement(0, RASTERIZATION_COPY_BIT, tiles), "copy reads the base tile");
	check(!draw_needs_replacement(7, first, tiles), "an unused resident peer is irrelevant");
	check(draw_needs_replacement(7, second, tiles), "TEXEL1 wraps from tile seven to zero");
	check(!draw_needs_replacement(7, first | second | RASTERIZATION_CONVERT_ONE_BIT, tiles),
	      "conversion reuses the base sample");
	check(draw_needs_replacement(7, first | second | RASTERIZATION_CONVERT_ONE_BIT | RASTERIZATION_BILERP_1_BIT, tiles),
	      "bilinear cycle still samples TEXEL1");
	check(draw_needs_replacement(0, pipelined, tiles), "pipelined TEXEL1 reuses tile zero");
	check(!draw_needs_replacement(7, pipelined, tiles), "pipelined TEXEL1 ignores the peer");

	const auto lod = first | RASTERIZATION_TEX_LOD_ENABLE_BIT | RASTERIZATION_USES_LOD_BIT;
	check(draw_needs_replacement(0, lod, tiles), "LOD zero still reads the resident base");
	check(draw_needs_replacement(0 | (3 << 3), lod, tiles), "magnification reads level zero");
	check(draw_needs_replacement(0, second | RASTERIZATION_TEX_LOD_ENABLE_BIT, tiles),
	      "distant TEXEL1 alone collapses to the base at max level zero");
	check(!draw_needs_replacement(0, RASTERIZATION_TEX_LOD_ENABLE_BIT, tiles), "no texel read");
	check(!draw_needs_replacement(6 | TRIANGLE_SETUP_TILE_HIRES_TEX_RECT_BIT, lod, tiles),
	      "rectangle metadata cannot extend the mip range");
	check(draw_needs_replacement(6 | (2 << 3), lod, tiles), "a distant mip can wrap");
	check(!draw_needs_replacement(6 | (1 << 3), lod, tiles), "levels past the limit are excluded");
	check(draw_needs_replacement(6 | (1 << 3), lod | RASTERIZATION_DETAIL_LOD_ENABLE_BIT, tiles),
	      "detail can advance beyond max level");
	tiles[0].replacement.repl_desc_index = detail::hires_invalid_descriptor_index();
	check(!draw_needs_replacement(0, first, tiles), "a pending upload has no descriptor");
	tiles[0].replacement = resident;
	tiles[0].replacement.repl_w = 0;
	check(!draw_needs_replacement(0, first, tiles), "incomplete dimensions cannot be sampled");

	tiles[0].replacement = resident;
	tiles[0].replacement.repl_orig_w = 0;
	check(!draw_needs_replacement(0, first, tiles), "zero original dimensions cannot be sampled");

	detail::HiresRasterBatches batches;
	StaticRasterizationState normalized = {};
	normalized.flags = first;
	auto miss = batches.record(normalized, 0, tiles, 0, true, false);
	check(!batches.dispatch(miss.static_index, true, false).replace, "miss-only list uses native shader");
	tiles[0].replacement = resident;
	auto hit = batches.record(normalized, 0, tiles, 0, true, false);
	tiles[0].replacement = {};
	auto later = batches.record(normalized, 0, tiles, 0, true, false);
	check(hit.static_index == miss.static_index && hit.static_index == later.static_index,
	      "replacement eligibility must not split the work list");
	check(batches.tile_cache().data()[hit.tile_indices[0]].replacement.repl_desc_index == resident.repl_desc_index &&
	      hit.tile_indices[0] != later.tile_indices[0], "selection and GPU indices use the same tile snapshot");
	for (bool presented : { false, true })
	{
		const auto pinned = batches.dispatch(hit.static_index, presented, true);
		const auto normal = batches.dispatch(hit.static_index, presented, false);
		check(pinned.replace == presented && normal.replace == presented,
		      "a mixed list uses the replacement shader only in the presented pass, even when pinned");
		check(!pinned.allow_generic && normal.allow_generic,
		      "only unpinned draws may fall back on a specialization cache miss");
	}
	normalized.flags = second;
	auto other = batches.record(normalized, 0, tiles, 0, true, false);
	check(!batches.dispatch(other.static_index, true, false).replace, "other static states are independent");
	auto kill = batches.record(normalized, 0, tiles, INSTANCE_HIRES_ALPHA_KILL_BIT, true, false);
	check(batches.dispatch(kill.static_index, true, false).replace, "alpha kill independently requires replacement shading");
	batches.reset();
	check(!batches.any() && batches.static_cache().empty() && batches.tile_cache().empty(),
	      "cache reuse forgets previous hits and tile snapshots");
	tiles[1].replacement = resident;
	batches.record(normalized, 0, tiles, 0, false, false);
	check(!batches.any(), "detached providers cannot select replacement");
	batches.record(normalized, 0, tiles, 0, true, true);
	check(!batches.any(), "ubershader bypasses replacement");
	auto peer = batches.record(normalized, 0, tiles, 0, true, false);
	check(batches.tile_cache().data()[peer.tile_indices[1]].replacement.repl_desc_index == resident.repl_desc_index &&
	      peer.tile_indices[0] != peer.tile_indices[1], "TEXEL1 snapshots its own tile");
	check(batches.any(), "normalized TEXEL1 selects the resident peer");

	// Exercise the same prepare -> normalize -> record path as the renderer.
	// Only lookup installs the descriptor and only normalization enables TEXEL0.
	struct LateBinding
	{
		TileInfo *snapshot;
		TileReplacementMeta descriptor;
		struct Binding
		{
			uint8_t instance_flags(StaticRasterizationFlags) const { return 0; }
		};
		Binding prepare_draw(unsigned tile, StaticRasterizationFlags flags, const DepthBlendState &,
		                     const detail::HiresRectRead &rect_read)
		{
			check(flags == RASTERIZATION_USES_TEXEL1_BIT, "lookup sees the original flags");
			check(rect_read.valid && rect_read.hi[1] == 160, "lookup sees what the rectangle reads");
			snapshot[tile].replacement = descriptor;
			return {};
		}
		bool attached() const { return true; }
	} late = { tiles, resident };
	auto finalize = [&](const LateBinding::Binding &) {
		check(tiles[3].replacement.repl_w == resident.repl_w, "lookup runs before normalization");
		StaticRasterizationState draw = {};
		draw.flags = first;
		return draw;
	};
	batches.reset();
	detail::HiresRectRead rect_read;
	rect_read.hi[1] = 160;
	rect_read.valid = true;
	auto queued = batches.prepare_and_record(late, 3, tiles, normalized, {}, rect_read, false, finalize);
	check(batches.any() && batches.static_cache().data()[queued.static_index].flags == first,
	      "renderer records normalized state with the newly resolved hit");
	check(batches.tile_cache().data()[queued.tile_indices[3]].replacement.repl_w == resident.repl_w,
	      "renderer snapshots the resolved tile");
	batches.reset();
	batches.prepare_and_record(late, 3, tiles, normalized, {}, rect_read, true, finalize);
	check(!batches.any(), "renderer forwards ubershader mode to selection");

	check_disable_presentation();
	check_filter_specialization();
	return 0;
}
