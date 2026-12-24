// SPDX-License-Identifier: MIT
#ifndef FB_EFFECT_H_
#define FB_EFFECT_H_

// Sampling the game's own picture at the resolution it was drawn at (ADR-0045).
//
// Each TMEM instance is NUM_SLICES copies of TMEM (tmem_update.comp,
// FB_EFFECT): the native texels, a mask, and one copy per upscaled sample.
// Where the mask is set, a native texel is SCALING_FACTOR x SCALING_FACTOR
// fine texels, and sampling works on that fine grid: the coordinate is scaled,
// the tile clamp covers the whole last texel, and mask and mirror act on the
// native texel. The filter then runs between fine texels. Where any texel the
// filter weighs has no mask, the draw takes the native path unchanged.
//
// The console's sample of texel n at the top-left corner of a pixel becomes
// that pixel's top-left subsample, so a one-to-one copy is exact.

const int FB_EFFECT_NUM_SAMPLES = SCALING_FACTOR * SCALING_FACTOR;
const int FB_EFFECT_NUM_SLICES = FB_EFFECT_NUM_SAMPLES + 2;

const int FB_EFFECT_OFF = 0;       // always the native path
const int FB_EFFECT_TRIANGLE = 1;  // st is this subsample's own coordinate
const int FB_EFFECT_RECTANGLE = 2; // st is the native pixel's; offset leads to the subsample

struct FBEffectSample
{
	ivec2 st;     // 1/32 native texel
	ivec2 offset; // 1/32 fine texel
	int mode;
};

struct FBEffectTaps
{
	ivec2 st0, st1; // native texels after mask and mirror
	ivec2 frac;     // between fine texels, 1/32
	uint instance00, instance10, instance01, instance11;
};

// The offset of a subsample from the native sample of its pixel. A rectangle
// drawn backwards runs through each texel backwards too, so that every
// subsample stays in the texel the native sample read and strips meet.
ivec2 fb_effect_rectangle_offset(ivec2 sub, ivec2 dst_dx, ivec2 dst_dy)
{
	ivec2 x = mix(ivec2(SCALING_FACTOR - 1 - sub.x), ivec2(sub.x), greaterThanEqual(dst_dx, ivec2(0)));
	ivec2 y = mix(ivec2(SCALING_FACTOR - 1 - sub.y), ivec2(sub.y), greaterThanEqual(dst_dy, ivec2(0)));
	// dst is 1/32 texel << 16 per native pixel. Scaling to fine texels cancels
	// the division by the number of subsamples.
	return ((abs(dst_dx) >> 4) * x + (abs(dst_dy) >> 4) * y) >> 12;
}

// The picture's pixel size (TextureSize) at a native texel, 0 where it is not a
// picture's. The halves of a 32-bit texel are loaded together.
int fb_effect_pixel_size(TileInfo tile, uint instance, ivec2 st)
{
	uint byte_offset = tile.offset + tile.stride * uint(st.y) + ((uint(st.x) << min(uint(tile.size), 2u)) >> 1u);
	byte_offset &= int(tile.size) == 3 ? 0x7ffu : 0xfffu;
	uint index = ((byte_offset >> 1) ^ ((uint(st.y) & 1u) << 1)) ^ 1u;
	return int(tmem16.instances[instance + 1u].elems[index]);
}

// clamp_and_shift_coord on the fine grid.
int fb_effect_coord(bool clamp_bit, int coord, int offset, int lo, int hi, int shift)
{
	coord = clamp(coord, -0x8000, 0x7fff);
	if (shift < 11)
		coord = (coord * SCALING_FACTOR + offset) >> shift;
	else
		coord = ((coord << (32 - shift)) >> 16) * SCALING_FACTOR + (offset << (16 - shift));

	coord -= (lo << 3) * SCALING_FACTOR;
	if (clamp_bit)
	{
		int last_texel = ((hi >> 2) - (lo >> 2)) & 0x3ff;
		coord = clamp(coord, 0, (last_texel * SCALING_FACTOR + SCALING_FACTOR - 1) << 5);
	}
	return coord;
}

// A native texel after mask and mirror, and its subsample, which mirrors with it.
int fb_effect_wrap(int fine, int mask, bool mirror, out int sub)
{
	int texel = fine >> SCALING_LOG2;
	sub = fine & (SCALING_FACTOR - 1);
	if (mask != 0)
	{
		int period = 1 << mask;
		if (mirror && (texel & period) != 0)
		{
			texel ^= period - 1;
			sub = SCALING_FACTOR - 1 - sub;
		}
		texel &= period - 1;
	}
	return texel;
}

uint fb_effect_instance(uint instance, int sub_x, int sub_y)
{
	return instance + 2u + uint(sub_y * SCALING_FACTOR + sub_x);
}

bool fb_effect_taps(TileInfo tile, uint instance, FBEffectSample s, bool sample_quad, bool tlut, bool mid_texel,
                    out FBEffectTaps taps)
{
	taps.st0 = ivec2(0);
	taps.st1 = ivec2(0);
	taps.frac = ivec2(0);
	taps.instance00 = instance;
	taps.instance10 = instance;
	taps.instance01 = instance;
	taps.instance11 = instance;
	if (s.mode == FB_EFFECT_OFF)
		return false;

	int flags = int(tile.flags);
	bool mirror_s = (flags & TILE_INFO_MIRROR_S_BIT) != 0;
	bool mirror_t = (flags & TILE_INFO_MIRROR_T_BIT) != 0;
	bool clamp_s = (flags & TILE_INFO_CLAMP_S_BIT) != 0;
	ivec2 fine = ivec2(
			fb_effect_coord(clamp_s, s.st.x, s.offset.x, int(tile.slo), int(tile.shi), int(tile.shift_s)),
			fb_effect_coord((flags & TILE_INFO_CLAMP_T_BIT) != 0, s.st.y, s.offset.y,
			                int(tile.tlo), int(tile.thi), int(tile.shift_t)));
	if (sample_quad || tlut)
		taps.frac = fine & 31;
	fine >>= 5;

	ivec2 sub0, sub1;
	taps.st0.x = fb_effect_wrap(fine.x, int(tile.mask_s), mirror_s, sub0.x);
	taps.st0.y = fb_effect_wrap(fine.y, int(tile.mask_t), mirror_t, sub0.y);
	taps.st1.x = fb_effect_wrap(fine.x + 1, int(tile.mask_s), mirror_s, sub1.x);
	taps.st1.y = fb_effect_wrap(fine.y + 1, int(tile.mask_t), mirror_t, sub1.y);
	// As in the native path: T of the second row is relative to the first's low 8 bits.
	int tdiff = max(taps.st1.y - taps.st0.y, -255);
	taps.st0.y &= 0xff;
	taps.st1.y = taps.st0.y + tdiff;

	int texel_size = int(tile.size);
	int pixel_size = fb_effect_pixel_size(tile, instance, taps.st0);

	if (pixel_size > texel_size && s.mode == FB_EFFECT_RECTANGLE && !sample_quad && !(mirror_s && int(tile.mask_s) != 0))
	{
		// Each pixel of the picture is several texels wide: a 16-bit picture
		// read as 8-bit texels gives the high or the low byte. The native
		// sample decides which part it is, the subsample only where in the
		// pixel it is taken.
		int texels_log2 = pixel_size - texel_size;
		int texel = clamp_and_shift_coord(clamp_s, s.st.x, int(tile.slo), int(tile.shi), int(tile.shift_s)) >> 5;
		int offset = int(tile.shift_s) < 11 ? s.offset.x >> int(tile.shift_s) : s.offset.x << (16 - int(tile.shift_s));
		int sub_x = clamp(offset >> (5 + texels_log2), 0, SCALING_FACTOR - 1);
		taps.st0.x = texel_mask_s(tile, texel);
		taps.st1 = taps.st0;
		taps.frac = ivec2(0);
		if (fb_effect_pixel_size(tile, instance, taps.st0) != pixel_size)
			return false;
		taps.instance00 = fb_effect_instance(instance, sub_x, sub0.y);
		taps.instance10 = taps.instance00;
		taps.instance01 = taps.instance00;
		taps.instance11 = taps.instance00;
		return true;
	}

	// Only taps with a weight count: the last row of a strip has no row below.
	bool upper = taps.frac.x + taps.frac.y >= 32;
	bool middle = mid_texel && all(equal(taps.frac, ivec2(16)));
	bool filtered = sample_quad;
	bool valid = true;
	if (!filtered || !upper || middle)
		valid = pixel_size == texel_size;
	if (filtered && (upper || middle || taps.frac.x != 0))
		valid = valid && fb_effect_pixel_size(tile, instance, ivec2(taps.st1.x, taps.st0.y)) == texel_size;
	if (filtered && (upper || middle || taps.frac.y != 0))
		valid = valid && fb_effect_pixel_size(tile, instance, ivec2(taps.st0.x, taps.st1.y)) == texel_size;
	if (filtered && (upper || middle))
		valid = valid && fb_effect_pixel_size(tile, instance, taps.st1) == texel_size;
	if (!valid)
		return false;

	taps.instance00 = fb_effect_instance(instance, sub0.x, sub0.y);
	taps.instance10 = fb_effect_instance(instance, sub1.x, sub0.y);
	taps.instance01 = fb_effect_instance(instance, sub0.x, sub1.y);
	taps.instance11 = fb_effect_instance(instance, sub1.x, sub1.y);
	return true;
}

// Copy mode: a 16-bit copy moves one texel per pixel in S whatever the steps
// are (interpolate_st_copy), so S advances by the subsample itself. st is the
// shifted coordinate of the native sample.
bool fb_effect_copy(TileInfo tile, uint instance, ivec2 st, int s_offset, ivec2 sub, int t_line_step, out int texel)
{
	texel = 0;
	if (global_constants.fb_info.fb_size != 2 || int(tile.size) != 2)
		return false;

	int t_offset = fb_effect_rectangle_offset(ivec2(0, sub.y), ivec2(0), ivec2(0, t_line_step)).y;
	t_offset = int(tile.shift_t) < 11 ? t_offset >> int(tile.shift_t) : t_offset << (16 - int(tile.shift_t));
	ivec2 fine = ivec2((((st.x >> 5) + s_offset) << SCALING_LOG2) + sub.x,
	                   (st.y * SCALING_FACTOR + t_offset) >> 5);
	ivec2 fine_sub;
	ivec2 native = ivec2(
			fb_effect_wrap(fine.x, int(tile.mask_s), (int(tile.flags) & TILE_INFO_MIRROR_S_BIT) != 0, fine_sub.x),
			fb_effect_wrap(fine.y, int(tile.mask_t), (int(tile.flags) & TILE_INFO_MIRROR_T_BIT) != 0, fine_sub.y));
	if (fb_effect_pixel_size(tile, instance, native) != 2)
		return false;

	texel = sample_texture_copy_word(tile, fb_effect_instance(instance, fine_sub.x, fine_sub.y), native, 0, false, false);
	return true;
}

#endif
