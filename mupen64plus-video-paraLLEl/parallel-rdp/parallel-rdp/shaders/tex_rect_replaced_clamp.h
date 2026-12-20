// SPDX-License-Identifier: MIT
#ifndef TEX_RECT_REPLACED_CLAMP_H_
#define TEX_RECT_REPLACED_CLAMP_H_

// The footprint clamp of upscaled, replaced texture rectangles (ADR-0011
// amendment of 2026-12-20).
//
// The edge clamp (tex_rect_edge_clamp.h) leaves replaced tiles alone: inside
// the last native pixel the upscaled samples carry replacement detail, so a
// screen-space clamp would flatten it. Their replacement filter still reached
// past the rectangle's native footprint: its tap pair crossed into the next
// native texel's replacement block (an atlas neighbour, or with wrap or mirror
// the opposite edge of the tile), and so did samples past the last native
// sample or before the first one at a fractional edge.
//
// This clamp acts in replacement texel space instead. The footprint is the
// native texels the rectangle's native samples read; per sampled tile and mip
// level it becomes a range of replacement texels, and every replacement tap
// is clamped into it (hires_addressing.h, hires_footprint_taps). Samples
// keep their own coordinates otherwise, so the detail inside the footprint
// stays.
//
// This file gives the native samples' coordinates. sample_texture maps them
// into each tile's texels. Only the replacement rasterizer variants include
// it, and only above 1x is it called.

// The smallest and largest S and T (x, y: smallest; z, w: largest) of a
// texture rectangle's native samples, as the shading loop interpolates them
// before the tile shift. ST is affine across a rectangle, so the extremes are
// at the corners of the native sample box; all four corners are taken, which
// covers negative rates and swapped axes. Each corner is evaluated as the edge
// clamp evaluates a clamped sample there: tex_rect_row_stzw for its row, then
// the column step from the shared interpolation base.
ivec4 tex_rect_native_st_bounds(TexRectFootprint fp, int xh, int yh, ivec4 stzw, ivec4 dstzw_dx,
                                ivec4 dstzw_de, int interpolation_base_x, bool perspective)
{
	ivec4 row_lo = tex_rect_row_stzw(xh, yh, stzw, dstzw_dx, dstzw_de, fp.lo.y);
	ivec4 row_hi = tex_rect_row_stzw(xh, yh, stzw, dstzw_dx, dstzw_de, fp.hi.y);
	int dx_lo = fp.lo.x - interpolation_base_x;
	int dx_hi = fp.hi.x - interpolation_base_x;
	ivec2 a = interpolate_st_single(row_lo, dstzw_dx, dx_lo, perspective);
	ivec2 b = interpolate_st_single(row_lo, dstzw_dx, dx_hi, perspective);
	ivec2 c = interpolate_st_single(row_hi, dstzw_dx, dx_lo, perspective);
	ivec2 d = interpolate_st_single(row_hi, dstzw_dx, dx_hi, perspective);
	return ivec4(min(min(a, b), min(c, d)), max(max(a, b), max(c, d)));
}

#endif
