#include <cstdlib>
#include <iostream>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_pass_policy.hpp"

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
	check(draw_needs_replacement(6 | (2 << 3), lod, tiles), "a distant mip can wrap");
	check(!draw_needs_replacement(6 | (1 << 3), lod, tiles), "levels past the limit are excluded");
	check(draw_needs_replacement(6 | (1 << 3), lod | RASTERIZATION_DETAIL_LOD_ENABLE_BIT, tiles),
	      "detail can advance beyond max level");
	tiles[0].replacement.repl_desc_index = detail::hires_invalid_descriptor_index();
	check(!draw_needs_replacement(0, first, tiles), "a pending upload has no descriptor");
	tiles[0].replacement = resident;
	tiles[0].replacement.repl_w = 0;
	check(!draw_needs_replacement(0, first, tiles), "incomplete dimensions cannot be sampled");

	detail::HiresRasterBatches batches;
	batches.record(3, 0, first, tiles, false);
	check(!batches.use_replacement(3, true), "miss-only list uses native shader");
	tiles[0].replacement = resident;
	batches.record(3, 0, first, tiles, false);
	tiles[0].replacement = {};
	batches.record(3, 0, first, tiles, false);
	check(batches.use_replacement(3, true), "a later miss must preserve the earlier hit");
	check(!batches.use_replacement(3, false), "even a mixed list writes native RDRAM");
	check(!batches.use_replacement(4, true), "other static states are independent");
	batches.record(4, 0, first, tiles, true);
	check(batches.use_replacement(4, true), "alpha kill independently requires replacement shading");
	batches.reset();
	check(!batches.use_replacement(3, true), "cache reuse forgets previous hits");
	return 0;
}
