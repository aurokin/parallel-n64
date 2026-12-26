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

// The native filter puts texel i's centre on integer coordinate i, and hires_tap_position() adds the half
// texel that shows it in the middle of its replacement block. So the coordinate the hardware computes for a
// native pixel belongs to that pixel's centre. An upscaled rectangle evaluates it at each output pixel's
// upper-left corner instead, which moves the picture by 1/2 - 1/(2N) native pixels to the upper left. This
// offset puts output pixel j of N at (j + 1/2)/N - 1/2 native pixels from that centre. It is 0 at 1x.
//
// A rectangle drawn smaller than its texture steps by more than a texel, and the hardware skips the texels
// between two native pixels. Half such a step back from the first texel's centre is before the texture's edge,
// so the way back is at most half a texel: the output pixels then spread over the skipped texels, and
// rectangles that show neighbouring parts of one picture join without a gap.
int hires_filtered_rectangle_offset(int delta_x, int delta_y, int scaling_log2)
{
	if (scaling_log2 == 0)
		return 0;
	const int half_texel = 16 << 16;
	int back = hires_point_center_offset(delta_x, delta_y, 0);
	back = back > half_texel ? half_texel : back;
	back = back < -half_texel ? -half_texel : back;
	return hires_point_center_offset(delta_x, delta_y, scaling_log2) - back;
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

// The bilinear tap of the next mip level from this level's, without dividing.
// Exact only when this level's dimension L is even, so the next one is L / 2;
// otherwise call hires_scaled_tap with the next level's dimension.
//
// A bilinear tap is t = c * L / (32 * orig_dim) - 1/2, returned as
// base = floor(t) and phase = floor(256 * frac(t)). At L / 2 the same
// coordinate gives t' = (t + 1/2) / 2 - 1/2 = (t - 1/2) / 2. Write
// base = 2a + b with b in {0, 1} and frac(t) = f, so
// 256 * t' = 256a + 128b - 64 + 128f, and floor(128f) = floor(phase / 2)
// because floor(floor(x) / 2) = floor(x / 2). The sum after 256a lies in
// [-64, 191], so a negative value borrows one from a.
HiresTap hires_next_level_tap(HiresTap tap)
{
	int value = (tap.base & 1) * 128 + (tap.phase >> 1) - 64;
	HiresTap next;
	next.base = (tap.base >> 1) - (value < 0 ? 1 : 0);
	next.phase = value & 255;
	return next;
}

// The final replacement tap of a clamped axis: one replacement texel inside the
// end of the native tile extent. It depends only on the tile and the level.
HiresTap hires_clamp_last_tap(int extent_texels, int level_dim, int orig_dim)
{
	HiresTap last = hires_scaled_tap(extent_texels * 32, level_dim, orig_dim, false);
	last.base--;
	return last;
}

// Clamp at the final replacement texel so the last native texel retains its
// entire footprint. last is hires_clamp_last_tap for this tile and level.
HiresTap hires_clamp_tap(HiresTap tap, HiresTap last)
{
	if (tap.base > last.base || (tap.base == last.base && tap.phase > last.phase))
		tap = last;
	if (tap.base < 0)
	{
		tap.base = 0;
		tap.phase = 0;
	}
	return tap;
}

// The footprint clamp of a replaced texture rectangle (ADR-0011 amendment of
// 2026-12-20). The rectangle's native samples read the native texels
// [lo_texel, hi_texel) of the tile (tile-relative, after shift, unmasked, as
// the replacement coordinate is). At one mip level of dimension level_dim
// that is [lo_texel * r, hi_texel * r) replacement texels, r = level_dim /
// orig_dim. The bounds below keep every texel the filter reads inside it:
//
// - linear: the tap t reads floor(t) and floor(t) + 1 with weight frac(t), so
//   t stays in [lo_texel * r, hi_texel * r - 1], as hires_clamp_tap keeps a
//   clamped tile in [0, extent * r - 1]. The last native texel keeps its whole
//   replacement block; the far tap of the last position has weight 0.
// - nearest: the tap reads texel floor(t) only, so its texel stays in
//   [floor(lo_texel * r), ceil(hi_texel * r) - 1].
//
// Exact integers, as hires_scaled_tap; bounds are tap values (base, phase).
struct HiresFootprintTaps
{
	HiresTap lo;
	HiresTap hi;
};

HiresFootprintTaps hires_footprint_taps(int lo_texel, int hi_texel, int level_dim, int orig_dim, bool linear_filter)
{
	HiresFootprintTaps bounds;
	bounds.lo = hires_scaled_tap(lo_texel * 32, level_dim, orig_dim, false);
	bounds.hi = hires_scaled_tap(hi_texel * 32, level_dim, orig_dim, false);
	if (linear_filter)
		bounds.hi.base--;
	else
	{
		// The last texel that overlaps the footprint; any phase in it reads it.
		if (bounds.hi.phase == 0)
			bounds.hi.base--;
		bounds.hi.phase = 255;
	}
	return bounds;
}

// Clamp a tap to the footprint. The low bound wins when the footprint is
// narrower than the filter (a pack below the native size).
HiresTap hires_footprint_clamp_tap(HiresTap tap, HiresFootprintTaps bounds)
{
	if (tap.base > bounds.hi.base || (tap.base == bounds.hi.base && tap.phase > bounds.hi.phase))
		tap = bounds.hi;
	if (tap.base < bounds.lo.base || (tap.base == bounds.lo.base && tap.phase < bounds.lo.phase))
		tap = bounds.lo;
	return tap;
}

// The native texels a rectangle's native samples read on one axis, from the
// smallest and largest coordinate of those samples (fp5, after the tile's
// shift and origin): [floor(lo), floor(hi) + 1) for point sampling, and
// [floor(lo), ceil(hi) + 1) for the native bilinear filter, which at a
// fractional hi also reads the texel after floor(hi).
int hires_footprint_lo_texel(int lo_fp5)
{
	return lo_fp5 >> 5;
}

int hires_footprint_hi_texel(int hi_fp5, bool native_bilinear)
{
	return ((native_bilinear ? hi_fp5 + 31 : hi_fp5) >> 5) + 1;
}

// Native bilinear coordinates center on integers.
HiresTap hires_tap_position_clamped(int coord_fp5, bool native_bilinear, bool linear_filter,
                                    int level_dim, int orig_dim, bool clamp_bit, HiresTap last)
{
	HiresTap tap = hires_scaled_tap(coord_fp5 + (native_bilinear ? 16 : 0), level_dim, orig_dim, linear_filter);
	return clamp_bit ? hires_clamp_tap(tap, last) : tap;
}

HiresTap hires_tap_position(int coord_fp5, bool native_bilinear, bool linear_filter,
                            int level_dim, int orig_dim, bool clamp_bit, int extent_texels)
{
	return hires_tap_position_clamped(coord_fp5, native_bilinear, linear_filter, level_dim, orig_dim, clamp_bit,
	                                  hires_clamp_last_tap(extent_texels, level_dim, orig_dim));
}

// Per-level constants (ADR-0033). The rasterizer reads each tile snapshot's
// clamp tap and wrap period from a table the CPU fills with the functions
// above (HiresTileLevels), instead of dividing again for every pixel. One
// 16-byte entry per tile snapshot and mip level: the S period and clamp-tap
// words, then the T period and clamp-tap words.
//
// A 16-bit dimension has at most 16 levels.
const int HIRES_TILE_LEVELS = 16;

int hires_tile_level_slot(int tile_index, int level)
{
	return tile_index * HIRES_TILE_LEVELS + level;
}

// The rasterizer's dimension of one mip level.
int hires_level_dim(int dim, int level)
{
	int level_dim = dim >> level;
	return level_dim > 1 ? level_dim : 1;
}

// The words hold the exact integers, not a rounded or saturated form. With
// 12-bit tile bounds the extent is in [-1022, 1024], so with 16-bit
// dimensions |last.base + 1| <= 1024 * 65535 < 2^26, and
// last.base + 1 + HIRES_LAST_BIAS fits 27 bits. Its low 23 bits and the
// phase fill the clamp-tap word; its high 4 bits go to bits 27-30 of the
// period word. That word has room only on a clamped axis: a clamped axis
// either does not wrap (its period is unused, stored as 0) or wraps inside
// an extent above 2^mask, so mask <= 9 and the period is below 2^25. An
// unclamped axis keeps the whole word for a period of up to 2^31 - 1
// (mask 15) and has no clamp tap. Every word is below 2^31, so both
// languages decode it with non-negative int arithmetic.
const int HIRES_LAST_BIAS = 1 << 26;
const int HIRES_LAST_LOW_BITS = 23;
const int HIRES_CLAMPED_PERIOD_BITS = 27;

int hires_level_period(int period_word, bool clamp_bit)
{
	return clamp_bit ? (period_word & ((1 << HIRES_CLAMPED_PERIOD_BITS) - 1)) : period_word;
}

// Only meaningful on a clamped axis.
HiresTap hires_level_last(int period_word, int last_word)
{
	HiresTap last;
	last.base = (((period_word >> HIRES_CLAMPED_PERIOD_BITS) << HIRES_LAST_LOW_BITS) | (last_word >> 8)) -
	            (HIRES_LAST_BIAS + 1);
	last.phase = last_word & 255;
	return last;
}

// Copy-mode replacement sampling. Native texel i spans [i, i + 1). Upscale
// factor k = 1 << scaling_log2 splits each native pixel into k output
// subpixels, and output subpixel j samples its own centre:
//
//     replacement texel = floor((s + (j + 1/2) / k) * level_dim / orig_dim)
//                       = floor((2 * (s * k + j) + 1) * level_dim / (2 * k * orig_dim))
//
// The numerator is odd * level_dim over the even 2 * k * orig_dim, and there
// is no rounding step, so there is no half-way tie to break. The centre can
// still land exactly on a replacement texel edge. Write r = p / q in lowest
// terms; the quotient is odd * p / (2 * k * q). The odd factor carries no
// power of two, so the quotient can be an integer only if 2 * k divides p,
// and then the centre with odd factor q is one. Hence: no centre ever lands
// on an edge if and only if p is not a multiple of 2 * k. At k = 4 that holds
// for 1, 2, 3, 4, 3/2, 30->60, 41->82 and 28->84, and fails for 8 or 8/3.
// At k = 1 it fails for every even p, including a 2x pack.
//
// An edge hit means the subpixel spans an even number of replacement texels
// and its centre is the edge between the middle two. floor takes the upper
// one: the half-open [i, i + 1) rule, in exact integers, so every driver
// agrees. The point path takes the same texel from the same centre
// (hires_point_center_offset), for example at 1x with a 2x pack.
//
// Positions are fixed point with HIRES_COPY_FRAC_BITS bits below the native
// texel: enough for the centre of a subpixel at k <= 8 and for half of one
// subrow of the RDP's 2^-10 texel T step.
const int HIRES_COPY_FRAC_BITS = 14;
const int HIRES_COPY_ONE = 1 << HIRES_COPY_FRAC_BITS;

// Copy S. The copy pipe moves whole texels: native pixel n shows texel s and
// discards the S fraction, so the native pixel's footprint is exactly [s, s + 1).
// Subpixel j of k covers [s + j/k, s + (j + 1)/k).
int hires_copy_subpixel_position(int texel, int subpixel, int scaling_log2)
{
	int subpixels = 2 * (texel * (1 << scaling_log2) + subpixel) + 1;
	return subpixels * (1 << (HIRES_COPY_FRAC_BITS - 1 - scaling_log2));
}

// Copy T. Span setup gives the upscaled row the T at its top edge,
// coord_fp5, after tile shift. line_step is the RDP's per-line T step
// (dT/de, fp5 with 16 interpolation bits). One row spans line_step / k, so
// its centre is half of that further on. With a unit step and an integer
// origin this is exactly hires_copy_subpixel_position(T, row, scaling_log2).
// tile_shift scales the step as shift_coord_delta does. A flipped (swapped
// axis) rectangle steps T along x instead; its dT/de is zero here.
//
// A texture rectangle first rebases coord_fp5 with
// hires_point_rectangle_origin_bias(origin, 0, line_step), as point
// rectangles do: the row starts at the shown native texel's low edge, or its
// high edge when T decreases. Without it, a T that decreases from texel n
// would centre its rows in texel n - 1.
int hires_copy_line_position(int coord_fp5, int line_step, int scaling_log2, int tile_shift)
{
	// fp5 << 16 is 21 fraction bits; drop 7 for HIRES_COPY_FRAC_BITS, one for
	// half a row and scaling_log2 for one row of k.
	int half_row = line_step >> (21 - HIRES_COPY_FRAC_BITS + 1 + scaling_log2);
	if (tile_shift < 11)
		half_row >>= tile_shift;
	else
		half_row *= 1 << (16 - tile_shift);
	return coord_fp5 * (1 << (HIRES_COPY_FRAC_BITS - 5)) + half_row;
}

// Native mask and mirror for a copy position, as the copy pipe applies them to
// the texel index. A mirrored texel reflects its fraction as
// ONE - 1 - fraction: that maps the half-open cells of the fixed-point grid
// onto each other, so subpixel j of a mirrored texel samples the mirror
// image of subpixel k - 1 - j, and an edge hit takes the lower texel there.
int hires_copy_remap_position(int position, int mask_bits, bool mirror)
{
	if (mask_bits == 0)
		return position;
	int texel = position >> HIRES_COPY_FRAC_BITS;
	int fraction = position & (HIRES_COPY_ONE - 1);
	int mask = 1 << mask_bits;
	if (mirror && (texel & mask) != 0)
		fraction = HIRES_COPY_ONE - 1 - fraction;
	if (mirror)
		texel ^= (texel & mask) != 0 ? mask - 1 : 0;
	texel &= mask - 1;
	return texel * HIRES_COPY_ONE + fraction;
}

// floor(position * level_dim / (orig_dim * ONE)), clamped to the image.
// Positions reaching the division are below orig_dim * ONE < 2^30. Their
// texel is below 2^15 (copy ST is 16-bit fp5 and a mask period is at most
// 2^15 texels), so texel * level_dim < 2^31. The remainder term is at most
// (orig_dim - 1) * ONE + (ONE - 1) * level_dim < 2^31 for 16-bit dimensions.
int hires_copy_texel(int position, int level_dim, int orig_dim)
{
	if (position <= 0)
		return 0;
	if (position >= orig_dim * HIRES_COPY_ONE)
		return level_dim - 1;
	int product = (position >> HIRES_COPY_FRAC_BITS) * level_dim;
	int whole = product / orig_dim;
	int numerator = (product - whole * orig_dim) * HIRES_COPY_ONE +
	                (position & (HIRES_COPY_ONE - 1)) * level_dim;
	int texel = whole + numerator / (orig_dim * HIRES_COPY_ONE);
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

// hires_address_texel for a bilinear pair, texel and texel + 1, with one
// division per pair instead of one per texel.
struct HiresTexelPair
{
	int first;
	int second;
};

int hires_clamp_texel(int texel, int level_dim)
{
	return texel < 0 ? 0 : (texel > level_dim - 1 ? level_dim - 1 : texel);
}

// One texel from its magnitude's quotient and remainder by the period, as
// hires_address_texel resolves it.
int hires_resolve_texel(int remainder, int quotient, bool negative, int level_dim, int period, int mode)
{
	bool reflect = mode == HIRES_ADDRESS_MIRROR ? (quotient & 1) != 0 : negative;
	return hires_clamp_texel(reflect ? period - 1 - remainder : remainder, level_dim);
}

HiresTexelPair hires_address_texel_pair(int texel, int level_dim, int period, int mode)
{
	HiresTexelPair pair;
	if (mode == HIRES_ADDRESS_CLAMP)
	{
		pair.first = hires_clamp_texel(texel, level_dim);
		pair.second = hires_clamp_texel(texel + 1, level_dim);
		return pair;
	}
	bool negative = texel < 0;
	int magnitude = negative ? -1 - texel : texel;
	int quotient = magnitude / period;
	int remainder = magnitude - quotient * period;
	pair.first = hires_resolve_texel(remainder, quotient, negative, level_dim, period, mode);

	// texel + 1 moves the magnitude up by one from texel >= 0, down by one
	// from texel <= -2, and from texel == -1 to the non-negative texel 0.
	bool next_negative = texel < -1;
	int next_remainder = negative ? remainder - 1 : remainder + 1;
	int next_quotient = quotient;
	if (!negative && next_remainder == period)
	{
		next_remainder = 0;
		next_quotient++;
	}
	else if (negative && next_remainder < 0)
	{
		next_remainder = period - 1;
		next_quotient--;
	}
	if (negative && !next_negative)
	{
		next_remainder = 0;
		next_quotient = 0;
	}
	pair.second = hires_resolve_texel(next_remainder, next_quotient, next_negative, level_dim, period, mode);
	return pair;
}

#endif
