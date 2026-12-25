// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_data_structures.hpp"

namespace RDP
{
namespace detail
{
// Bars, panels and frames drawn as two triangles, above 1x.
//
// Games draw 2D shapes as pairs of right triangles whose legs run along the
// screen axes, usually with corners between pixels (projected vertices are
// rounded to quarter pixels). Without anti-aliasing the console draws a pixel
// when its first sample lies in the shape, and then draws it whole, so a right
// or bottom edge between pixels reaches the end of its pixel and meets the
// rectangles and pictures beside it. Those stay on the pixel grid above 1x,
// where the triangles would end at their fractional edge and leave a strip of
// background.
//
// For the draws selected here the upscaled pass adds the missing part of the
// right column and the bottom row of native pixels (span_setup.comp).
// - Each half adds it only in native pixels whose first sample that half covers,
//   as the native pass decides it. The two halves of a bar add all of it; a lone
//   half, such as the head of an arrow, adds nothing the console does not draw.
// - Edges only move outwards. A left or top edge between pixels starts one
//   native pixel later on the console, but moving it in would open a gap to a
//   neighbour that is not selected and shares the edge.
//
// Selected are only draws whose added part cannot show anything wrong: no
// anti-aliasing (the console blends its edge pixels by coverage, and the VI
// filters them), no texture (its coordinates would run past the shape's art),
// no change of shade (it would run on past its last value and wrap), no alpha
// test, no depth (the shape is part of the scene) and no blending with the
// picture (neighbours would blend twice where they now share a pixel).
//
// Not solved: a neighbour that is not selected and starts at the shared edge. A
// see-through one blends over the added part, and a thin line drawn before the
// bar loses up to three quarters of a pixel to it.

// Half of a screen-aligned rectangle: one horizontal, one vertical and one
// slanted side. The horizontal side is where YM meets YH or YL; the two edges
// that span the triangle's height are the major one and the one YM leaves over.
inline bool triangle_is_half_screen_rectangle(const TriangleSetup &setup)
{
	if (setup.yl <= setup.yh || (setup.ym != setup.yh && setup.ym != setup.yl))
		return false;
	const int32_t other_slope = setup.ym == setup.yh ? setup.dxldy : setup.dxmdy;
	return (setup.dxhdy == 0) != (other_slope == 0);
}

// The corner of the horizontal and the slanted side, X in 1/2^15 pixels. The
// shader finds it in 32 bits; slopes that leave the RDP's X range do not qualify.
inline bool screen_rectangle_corner_in_range(const TriangleSetup &setup)
{
	const bool flat_top = setup.ym == setup.yh;
	const bool major_vertical = setup.dxhdy == 0;
	const int64_t slanted_x = !major_vertical ? setup.xh : flat_top ? setup.xl : setup.xm;
	const int64_t slope = !major_vertical ? setup.dxhdy : flat_top ? setup.dxldy : setup.dxmdy;
	// XH and XM are given at the line that holds YH, XL at YM.
	const int32_t from_y = major_vertical && flat_top ? setup.ym : setup.yh & ~3;
	const int64_t top = slanted_x + (setup.yh - from_y) * slope;
	const int64_t bottom = slanted_x + (setup.yl - from_y) * slope;
	const int64_t limit = int64_t(2047) << 15;
	return top >= -limit && top <= limit && bottom >= -limit && bottom <= limit;
}

inline bool shade_is_constant(const AttributeSetup &attr)
{
	return (attr.drdx | attr.dgdx | attr.dbdx | attr.dadx | attr.drde | attr.dgde | attr.dbde | attr.dade |
	        attr.drdy | attr.dgdy | attr.dbdy | attr.dady) == 0;
}

inline bool blend_cycle_reads_picture(const BlendModes &modes)
{
	return modes.blend_1a == BlendMode1A::MemoryColor || modes.blend_2a == BlendMode2A::MemoryColor;
}

// `uses_texture` comes from the draw's combiner: the renderer sets the
// USES_TEXEL bits of the raster flags only once it has queued the draw.
inline bool screen_triangle_has_native_footprint(const TriangleSetup &setup, const AttributeSetup &attr,
                                                 StaticRasterizationFlags raster_flags, bool uses_texture,
                                                 const DepthBlendState &depth_blend)
{
	const StaticRasterizationFlags excluded_raster =
			RASTERIZATION_AA_BIT | RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT | RASTERIZATION_ALPHA_TEST_BIT;
	const DepthBlendFlags excluded_blend =
			DEPTH_BLEND_AA_BIT | DEPTH_BLEND_DEPTH_TEST_BIT | DEPTH_BLEND_DEPTH_UPDATE_BIT;
	if (uses_texture || (raster_flags & excluded_raster) != 0 || (depth_blend.flags & excluded_blend) != 0)
		return false;
	// A forced blend mixes with the picture whether or not IMAGE_READ is set.
	if ((depth_blend.flags & DEPTH_BLEND_FORCE_BLEND_BIT) != 0 &&
	    (blend_cycle_reads_picture(depth_blend.blend_cycles[0]) ||
	     ((depth_blend.flags & DEPTH_BLEND_MULTI_CYCLE_BIT) != 0 &&
	      blend_cycle_reads_picture(depth_blend.blend_cycles[1]))))
		return false;
	return shade_is_constant(attr) && triangle_is_half_screen_rectangle(setup) && screen_rectangle_corner_in_range(setup);
}
}
}
