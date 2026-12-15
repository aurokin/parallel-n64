// SPDX-License-Identifier: MIT

#ifndef HIRES_MIP_FILTER_H_
#define HIRES_MIP_FILTER_H_

// The replacement filter mode is fixed for a session, so a specialized
// replacement pipeline folds it: bits 24-31 of the dither/size/format
// specialization constant carry mode + 1. The generic pipeline leaves that
// constant at zero and follows the frame's value, so one generic pipeline
// serves every mode while a specialized one compiles.
const int HIRES_FILTER_SPEC_SHIFT = 24;

uint hires_filter_select(int specialization, uint frame_filter)
{
	int folded = (specialization >> HIRES_FILTER_SPEC_SHIFT) & 0xff;
	return folded != 0 ? uint(folded - 1) : frame_filter;
}

// Return log2(max(1, footprint)) in Q8, where the footprint is the number of
// replacement texels one output pixel covers: delta * level_dim / (32 * orig_dim).
// delta is the native ST step (1/32 texels) across one *output* pixel; the
// rasterizer already divides it by the upscale factor (shading.h), so the
// factor must not appear here again. ST derivatives are differences of
// signed 17-bit coordinates. If the 16-bit dimension could overflow the
// product, discard one low bit of both sides before normalization.
uint hires_lod_q8(uint delta, uint level_dim, uint orig_dim)
{
	uint den = 32u * orig_dim;
	uint num;
	if (delta > 65535u)
	{
		num = (delta >> 1) * level_dim + (((delta & 1u) * level_dim) >> 1);
		den >>= 1;
	}
	else
		num = delta * level_dim;
	if (num <= den)
		return 0u;

	int exponent = findMSB(num) - findMSB(den);
	if (num < (den << exponent))
		exponent--;
	den <<= exponent;
	// Normalize to [1, 2) in Q15. The quotient and each successive
	// square fit in 32 bits. Each crossing of 2 emits one log bit.
	int shift = findMSB(den) - 15;
	shift = shift > 0 ? shift : 0;
	uint m = ((num >> shift) << 15) / (den >> shift);
	m = m < 65536u ? m : 65535u;
	uint lod = uint(exponent) << 8;
	for (uint bit = 128u; bit != 0u; bit >>= 1)
	{
		m = (m * m) >> 15;
		if (m >= 65536u)
		{
			m >>= 1;
			lod |= bit;
		}
	}
	return lod;
}

// Mix Q16 bilinear sums before unpremultiplying. Split the low byte
// so that even opaque white (255 * 255 * 65536) fits without uint64.
uint hires_mip_mix(uint a, uint b, uint fraction)
{
	uint lower = 256u - fraction;
	uint hi = (a >> 8) * lower + (b >> 8) * fraction;
	uint lo = (a & 255u) * lower + (b & 255u) * fraction;
	return hi + ((lo + 128u) >> 8);
}

uint hires_straight_channel(uint color, uint alpha)
{
	if (alpha == 0u)
		return 0u;
	uint value = (color + (alpha >> 1)) / alpha;
	return value < 255u ? value : 255u;
}

#endif
