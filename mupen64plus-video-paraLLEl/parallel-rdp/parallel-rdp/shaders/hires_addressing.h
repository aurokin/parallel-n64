// SPDX-License-Identifier: MIT

#ifndef HIRES_ADDRESSING_H_
#define HIRES_ADDRESSING_H_

// Replacement images are addressed in their own texel space. Native N64
// addressing (clamp to the last texel's origin, wrap/mirror per native texel)
// would hold or skip whole runs of replacement texels: a clamped strip freezes
// every replacement row inside its last native texel, and a wrap taken before
// scaling clamps bilinear taps at the image edge instead of repeating it.
// Scalar integer arithmetic keeps these helpers usable by both GLSL and the
// display-free C++ test.

// General N64 point triangles interpolate ST at the output pixel's upper-left sample.
// A continuous replacement reconstructs at its center. Keep the signed screen
// derivatives (including W) and offset before perspective division; a fixed
// texture-space bias would be wrong for scaled or rotated draws.
int hires_point_center_offset(int delta_x, int delta_y, int scaling_log2)
{
	return ((delta_x & ~0x1f) >> (scaling_log2 + 1)) +
	       ((delta_y & ~0x7fff) >> (scaling_log2 + 1));
}

// A point rectangle starts in floor(origin), including reflected rectangles
// authored at either edge of that texel. Rebase the constant origin phase to
// the low edge for positive traversal or the high edge for negative traversal;
// the signed half output-pixel step then moves inward. Apply after tile shift.
// Constant axes retain their authored phase. This is continuous reconstruction,
// not exact native floor sampling at arbitrary fractional texture rates.
int hires_point_rectangle_origin_bias(int origin_fp5, int delta_x, int delta_y)
{
	if (delta_x == 0 && delta_y == 0)
		return 0;
	return ((delta_x < 0 || delta_y < 0) ? 32 : 0) - (origin_fp5 & 31);
}

const int HIRES_ADDRESS_CLAMP = 0;
const int HIRES_ADDRESS_WRAP = 1;
const int HIRES_ADDRESS_MIRROR = 2;

// Native masking repeats a tile every (1 << mask_bits) texels. A clamp bit
// stops that repeat only when the tile extent fits within one period;
// otherwise the hardware still wraps inside the clamped range.
int hires_address_mode(int mask_bits, bool clamp_bit, bool mirror_bit, int extent_texels)
{
	if (mask_bits == 0)
		return HIRES_ADDRESS_CLAMP;
	if (clamp_bit && extent_texels <= (1 << mask_bits))
		return HIRES_ADDRESS_CLAMP;
	return mirror_bit ? HIRES_ADDRESS_MIRROR : HIRES_ADDRESS_WRAP;
}

// Tile extent in native texels from 10.2 SetTileSize bounds.
int hires_address_extent(int lo, int hi)
{
	return (hi >> 2) - (lo >> 2) + 1;
}

// Replacement texels per native repeat period at one mip level. Draw-time
// rebasing keys orig_dim to the mask period whenever a tile wraps inside its
// extent, so the period is exact there; rounding only matters for coordinates
// past a narrower tile's own extent, where native sampling reads unloaded TMEM.
int hires_address_period(int mask_bits, int level_dim, int orig_dim)
{
	if (mask_bits == 0 || orig_dim <= 0)
		return level_dim;
	int period = ((1 << mask_bits) * level_dim + orig_dim / 2) / orig_dim;
	return period > 1 ? period : 1;
}

// Keep the texel index separate from the eight subtexel bits. Even an
// extreme negative tile-relative coordinate must fit without shaderInt64.
struct HiresTap
{
	int base;
	int phase;
};

// Split before multiplying by the 16-bit replacement dimension. The native
// integer part fits in 15 magnitude bits (including masked copy coordinates).
// Divide toward zero, then adjust the remainder for floor on negative taps.
HiresTap hires_scaled_tap(int coord_fp5, int level_dim, int orig_dim, bool linear_filter)
{
	int product = (coord_fp5 >> 5) * level_dim;
	int whole = product / orig_dim;
	int numerator = (product - whole * orig_dim) * 32 + (coord_fp5 & 31) * level_dim;
	int denominator = orig_dim * 32;
	if (linear_filter)
		numerator -= denominator / 2;
	int delta = numerator / denominator;
	int remainder = numerator - delta * denominator;
	if (remainder < 0)
	{
		remainder += denominator;
		delta--;
	}
	HiresTap tap;
	tap.base = whole + delta;
	tap.phase = (remainder * 256) / denominator;
	return tap;
}

// Native bilinear coordinates center on integers. Clamp at the final
// replacement texel so the last native texel retains its entire footprint.
HiresTap hires_tap_position(int coord_fp5, bool native_bilinear, bool linear_filter,
                            int level_dim, int orig_dim, bool clamp_bit, int extent_texels)
{
	HiresTap tap = hires_scaled_tap(coord_fp5 + (native_bilinear ? 16 : 0), level_dim, orig_dim, linear_filter);
	if (clamp_bit)
	{
		HiresTap last = hires_scaled_tap(extent_texels * 32, level_dim, orig_dim, false);
		last.base--;
		if (tap.base > last.base || (tap.base == last.base && tap.phase > last.phase))
			tap = last;
		if (tap.base < 0)
		{
			tap.base = 0;
			tap.phase = 0;
		}
	}
	return tap;
}

// Copy strips use an uncentered ratio. Resolve exact half-texel ties upward.
int hires_copy_texel(int coord_fp5, int level_dim, int orig_dim)
{
	if (coord_fp5 <= 0)
		return 0;
	if (coord_fp5 >= orig_dim * 32)
		return level_dim - 1;
	HiresTap tap = hires_scaled_tap(coord_fp5, level_dim, orig_dim, false);
	int texel = tap.base + (tap.phase >= 128 ? 1 : 0);
	return texel < level_dim ? texel : level_dim - 1;
}

// Resolve one replacement texel index. GLSL leaves % undefined for negative
// operands, so reduce the magnitude first. A mirror pair can exceed INT_MAX.
int hires_address_texel(int texel, int level_dim, int period, int mode)
{
	if (mode != HIRES_ADDRESS_CLAMP)
	{
		bool negative = texel < 0;
		int magnitude = negative ? -1 - texel : texel;
		texel = magnitude % period;
		bool reflect = mode == HIRES_ADDRESS_MIRROR ? ((magnitude / period) & 1) != 0 : negative;
		if (reflect)
			texel = period - 1 - texel;
	}
	return texel < 0 ? 0 : (texel > level_dim - 1 ? level_dim - 1 : texel);
}

#endif
