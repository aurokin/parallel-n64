// Which triangles the upscaled pass draws on their native pixels
// (rdp_screen_triangle_policy.hpp): halves of screen-aligned rectangles, one
// colour, opaque and without depth. Everything else keeps its upscaled edges.
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_screen_triangle_policy.hpp"

#include <cstdio>
#include <initializer_list>

using namespace RDP;
using namespace RDP::detail;

namespace
{
unsigned failures;

void check(bool condition, const char *message)
{
	if (condition)
		return;
	fprintf(stderr, "FAIL: %s\n", message);
	failures++;
}

// The two halves of Pilotwings' altitude bar: 277.25 to 281.25 across, lines 165.25 to 192.
TriangleSetup lower_half()
{
	TriangleSetup s = {};
	s.yh = 661;
	s.ym = s.yl = 768;
	s.xh = s.xm = 1125 << 13; // the right side, and the slanted one at the top
	s.dxhdy = 0;
	s.dxmdy = -1225;
	s.dxldy = 1 << 17; // the horizontal side: never reached
	return s;
}

TriangleSetup upper_half()
{
	TriangleSetup s = {};
	s.yh = s.ym = 661;
	s.yl = 768;
	s.xh = 1125 << 13; // the slanted side at the top
	s.xl = 1109 << 13; // the left side
	s.dxhdy = -1225;
	s.dxmdy = -(1 << 17);
	s.dxldy = 0;
	return s;
}
}

int main()
{
	const DepthBlendState opaque = {};
	const AttributeSetup flat = {};
	const auto selected = [&](const TriangleSetup &half, StaticRasterizationFlags raster, const DepthBlendState &blend) {
		return screen_triangle_has_native_footprint(half, flat, raster, false, blend);
	};
	const auto with = [&](DepthBlendFlags flags) { DepthBlendState d = opaque; d.flags = flags; return d; };
	for (const TriangleSetup &half : { lower_half(), upper_half() })
	{
		check(selected(half, 0, opaque), "a flat opaque half is selected");
		check(selected(half, 0, with(DEPTH_BLEND_FORCE_BLEND_BIT)),
		      "a forced blend of the pixel with itself is opaque");
		check(!selected(half, RASTERIZATION_AA_BIT, with(DEPTH_BLEND_AA_BIT)),
		      "an anti-aliased draw is left alone");

		DepthBlendState blended = with(DEPTH_BLEND_FORCE_BLEND_BIT);
		blended.blend_cycles[0].blend_2a = BlendMode2A::MemoryColor;
		check(!selected(half, 0, blended), "a forced blend with the picture is left alone, IMAGE_READ or not");
		blended.flags = 0;
		check(selected(half, 0, blended), "a blend that is not forced does not mix");
		DepthBlendState second = with(DEPTH_BLEND_FORCE_BLEND_BIT);
		second.blend_cycles[1].blend_1a = BlendMode1A::MemoryColor;
		check(selected(half, 0, second), "the second cycle's blender does not run in 1-cycle mode");
		second.flags |= DEPTH_BLEND_MULTI_CYCLE_BIT;
		check(!selected(half, 0, second), "a second cycle that mixes with the picture is left alone");

		for (uint32_t depth : { DEPTH_BLEND_DEPTH_TEST_BIT, DEPTH_BLEND_DEPTH_UPDATE_BIT })
			check(!selected(half, 0, with(depth)), "a draw with depth is left alone");
		for (uint32_t raster : { RASTERIZATION_ALPHA_TEST_BIT, RASTERIZATION_FILL_BIT, RASTERIZATION_COPY_BIT })
			check(!selected(half, raster, opaque), "an alpha-tested, fill or copy draw is left alone");

		check(!screen_triangle_has_native_footprint(half, flat, 0, true, opaque), "a textured draw is left alone");
		// The flags still describe the draw before this one.
		for (uint32_t raster : { RASTERIZATION_USES_TEXEL0_BIT, RASTERIZATION_USES_TEXEL1_BIT,
		                         RASTERIZATION_USES_PIPELINED_TEXEL1_BIT })
			check(selected(half, raster, opaque), "the texture bits of the raster flags do not count");

		AttributeSetup shade = {};
		shade.r = shade.a = 200 << 16;
		check(screen_triangle_has_native_footprint(half, shade, 0, false, opaque), "one shade all over is flat");
		for (int32_t AttributeSetup::*slope : { &AttributeSetup::drdx, &AttributeSetup::dadx, &AttributeSetup::dgde,
		                                        &AttributeSetup::dade, &AttributeSetup::dbdy, &AttributeSetup::dady })
		{
			AttributeSetup sloped = shade;
			sloped.*slope = -1;
			check(!screen_triangle_has_native_footprint(half, sloped, 0, false, opaque), "a shade that changes is left alone");
		}
	}

	TriangleSetup s = lower_half();
	s.ym = 700;
	check(!triangle_is_half_screen_rectangle(s), "no horizontal side");
	s = lower_half();
	s.dxhdy = 12;
	check(!triangle_is_half_screen_rectangle(s), "no vertical side");
	s = lower_half();
	s.dxmdy = 0;
	check(!triangle_is_half_screen_rectangle(s), "no slanted side");
	s = lower_half();
	s.yh = s.yl;
	check(!triangle_is_half_screen_rectangle(s), "no height");

	// A slope that carries the corner out of the RDP's X range.
	check(screen_rectangle_corner_in_range(lower_half()) && screen_rectangle_corner_in_range(upper_half()),
	      "the corners of a bar on the screen are in range");
	for (int32_t slope : { 1 << 22, -(1 << 22) })
	{
		s = lower_half();
		s.dxmdy = slope;
		check(!screen_rectangle_corner_in_range(s) && !selected(s, 0, opaque), "a corner out of range is left alone");
		s = upper_half();
		s.dxhdy = slope;
		check(!screen_rectangle_corner_in_range(s) && !selected(s, 0, opaque), "a corner out of range is left alone");
	}
	return failures ? 1 : 0;
}
