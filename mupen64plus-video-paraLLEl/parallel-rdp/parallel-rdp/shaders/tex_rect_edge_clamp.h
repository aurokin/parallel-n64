// SPDX-License-Identifier: MIT
#ifndef TEX_RECT_EDGE_CLAMP_H_
#define TEX_RECT_EDGE_CLAMP_H_

// The edge clamp of upscaled texture rectangles.
//
// An unsnapped 1-cycle or 2-cycle texture rectangle evaluates S and T at every
// upscaled sample. The console evaluates them once per native pixel, at the
// pixel's top-left corner, so the upscaled samples that lie past the last
// native sample of a row or column (the right and bottom sub-samples of the
// last native pixel, and the samples a fractional edge covers before the first
// native pixel) reach texels the console never filtered for this rectangle:
// with wrap or mirror the opposite edge of the tile, in an atlas a neighbour.
//
// The clamp evaluates S and T at the sample's position clamped, per axis, to
// the upscaled positions of the rectangle's first and last native samples. A
// sample inside that box is unchanged. A sample outside it takes the texture
// coordinates of the nearest native sample in that axis, so its filter taps
// and weights are the ones native sampling used there. Only S and T move:
// coverage, shade, Z and dither keep the sample's own position.
//
// The native samples are the pixels the native pass shades for this
// rectangle: its edges, the anti-aliasing mode and the interlaced field
// decide them, the scissor does not. A scissored-off native pixel is still
// art of the rectangle, so samples next to the scissor are not clamped.
//
// A rectangle the native pass does not shade at all (thinner than its sample
// grid) has no footprint and is left unclamped. For one narrower than the
// sub-sample spacing (a quarter pixel) the box can take in a pixel the native
// pass does not shade; that only widens the box.
//
// At SCALING_FACTOR 1 every sample is a native sample, and the caller does
// not call into this file.

struct TexRectFootprint
{
	ivec2 lo; // upscaled position of the first native sample (x, y)
	ivec2 hi; // upscaled position of the last native sample (x, y)
	bool valid; // the native pass shades at least one pixel of the rectangle
};

// The first and last native pixel on one axis whose sub-samples can fall in
// [lo, hi), with lo, hi in 1/(1 << unit_log2) pixel: pixel p tests
// p * unit + offset for its sub-sample offsets, the smallest being min_offset
// and the largest max_offset.
ivec2 tex_rect_native_range(int lo, int hi, int unit_log2, int min_offset, int max_offset)
{
	int unit = 1 << unit_log2;
	// first p with p*unit + max_offset >= lo; last p with p*unit + min_offset < hi.
	int first = (lo - max_offset + unit - 1) >> unit_log2;
	int last = ((hi - min_offset + unit - 1) >> unit_log2) - 1;
	return ivec2(first, last);
}

// The native sample box of a texture rectangle (TRIANGLE_SETUP_FLIP_BIT set,
// vertical edges; rdp_tex_rect_policy.hpp), in upscaled pixels.
//
// Coverage (coverage.h) tests four sub-rows per pixel, the even ones at x
// offsets 0 and 4/8, the odd ones at 2/8 and 6/8. Without anti-aliasing a
// pixel is shaded only when its first sub-sample (sub-row 0, offset 0) is
// covered; with it, when any is.
TexRectFootprint tex_rect_footprint(int xh, int xl, int yh, int yl, bool aa, bool interlace, bool keep_odd)
{
	// X in 1/8 pixel (span_setup.comp's quantize_x; a rectangle's edges have no sticky bits), Y in 1/4 pixel.
	int x_lo = xh >> 12;
	int x_hi = xl >> 12;

	TexRectFootprint fp;
	ivec2 x_range, y_range;
	if (aa)
	{
		bool even_rows = false;
		bool odd_rows = false;
		if (yl - yh >= 2)
		{
			even_rows = true;
			odd_rows = true;
		}
		else if (yl - yh == 1)
		{
			even_rows = (yh & 1) == 0;
			odd_rows = !even_rows;
		}
		int min_offset = even_rows ? 0 : 2;
		int max_offset = odd_rows ? 6 : 4;
		x_range = tex_rect_native_range(x_lo, x_hi, 3, min_offset, max_offset);
		y_range = tex_rect_native_range(yh, yl, 2, 0, 3);
	}
	else
	{
		x_range = tex_rect_native_range(x_lo, x_hi, 3, 0, 0);
		y_range = tex_rect_native_range(yh, yl, 2, 0, 0);
	}

	// Native rows of the other field are never shaded (span_setup.comp).
	if (interlace)
	{
		int parity = keep_odd ? 1 : 0;
		if ((y_range.x & 1) != parity)
			y_range.x++;
		if ((y_range.y & 1) != parity)
			y_range.y--;
	}

	fp.valid = x_range.x <= x_range.y && y_range.x <= y_range.y;
	fp.lo = ivec2(x_range.x, y_range.x) * SCALING_FACTOR;
	fp.hi = ivec2(x_range.y, y_range.y) * SCALING_FACTOR;
	return fp;
}

ivec2 tex_rect_clamp_position(TexRectFootprint fp, ivec2 pos)
{
	return fp.valid ? clamp(pos, fp.lo, fp.hi) : pos;
}

int tex_rect_interpolate_snapped(int dvalue, int dy)
{
	int dy_shifted = dy >> SCALING_LOG2;
	int dy_masked = dy & (SCALING_FACTOR - 1);
	return dy_shifted * dvalue + dy_masked * (dvalue >> SCALING_LOG2);
}

// STZW of upscaled row y as span_setup.comp computes it, for a texture
// rectangle: no DO_OFFSET, a vertical left edge (dxhdy == 0), and not copy
// mode (copy rectangles never reach the clamp), so xfrac is the edge's own.
ivec4 tex_rect_row_stzw(int xh, int yh, ivec4 stzw, ivec4 dstzw_dx, ivec4 dstzw_de, int y)
{
	int dy = y - (yh >> 2) * SCALING_FACTOR;
	int xfrac = ((xh * SCALING_FACTOR) >> 7) & 0xff;
	ivec4 row = stzw + ivec4(tex_rect_interpolate_snapped(dstzw_de.x, dy),
	                         tex_rect_interpolate_snapped(dstzw_de.y, dy),
	                         tex_rect_interpolate_snapped(dstzw_de.z, dy),
	                         tex_rect_interpolate_snapped(dstzw_de.w, dy));
	ivec4 dx_step = (dstzw_dx >> 8) & ~1;
	ivec4 xfrac_term = ivec4(tex_rect_interpolate_snapped(dx_step.x, xfrac),
	                         tex_rect_interpolate_snapped(dx_step.y, xfrac),
	                         tex_rect_interpolate_snapped(dx_step.z, xfrac),
	                         tex_rect_interpolate_snapped(dx_step.w, xfrac));
	return ((row & ~0x1ff) - xfrac_term) & ~0x3ff;
}

// Copy-mode native-row T.
//
// Copy mode reduces S to the native pixel (interpolation.h's
// interpolate_st_copy), but span setup evaluates T at every upscaled row, so
// the lower rows of an unsnapped copy rectangle's native line can step to the
// next texel row, and those of its last line to one the console never shows.
// This is T at the first upscaled row of y's native line, which is the T the
// native pass uses for that line: span_setup.comp's value at that row, where
// copy mode has no xfrac term (SKIP_XFRAC) and the masked part of the snapped
// interpolation is zero.
int tex_rect_copy_native_row_t(int yh, int t, int dt_de, int y)
{
	int dy = (y & ~(SCALING_FACTOR - 1)) - (yh >> 2) * SCALING_FACTOR;
	return (t + (dy >> SCALING_LOG2) * dt_de) & ~0x3ff;
}

#endif
