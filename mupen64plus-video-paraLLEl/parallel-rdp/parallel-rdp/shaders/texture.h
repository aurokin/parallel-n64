/* Copyright (c) 2020 Themaister
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#ifndef TEXTURE_H_
#define TEXTURE_H_

#include "data_structures.h"

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
#include "hires_mip_filter.h"
#include "hires_addressing.h"
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require
layout(set = 3, binding = 0) uniform highp texture2D uHiresTextures[];
#endif

const int TEXTURE_FORMAT_RGBA = 0;
const int TEXTURE_FORMAT_YUV = 1;
const int TEXTURE_FORMAT_CI = 2;
const int TEXTURE_FORMAT_IA = 3;
const int TEXTURE_FORMAT_I = 4;
const uint HIRES_INVALID_DESC_INDEX = 0xffffffffu;

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
// The draw never reads texture alpha: filter RGB as stored, not weighted by it.
bool hires_raw_colour = false;
#endif

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
// Both sources hold the same mode; see hires_filter_select.
uint hires_filter_mode()
{
#ifdef RASTERIZER_SPEC_CONSTANT
	return hires_filter_select(DITHER_TEX_SIZE_TEX_FMT, global_constants.fb_info.hires_filter);
#else
	return global_constants.fb_info.hires_filter;
#endif
}
#endif

bool tile_uses_hires_replacement(TileInfo tile)
{
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	return global_constants.fb_info.hires_replacement != 0u &&
	       tile.repl_desc_index != HIRES_INVALID_DESC_INDEX &&
	       tile.repl_orig_w != 0u &&
	       tile.repl_orig_h != 0u &&
	       tile.repl_w != 0u &&
	       tile.repl_h != 0u;
#else
	return false;
#endif
}

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
// Per-axis replacement addressing for one draw, derived from the native tile.
struct HiresAddress
{
	ivec2 coord_fp5; // tile-relative native ST after shift, before clamp/mask
	bvec2 clamped;   // N64 clamp bits
	ivec2 mode;      // HIRES_ADDRESS_* per axis
	int tile_index;  // tile snapshot; selects its rows of hires_tile_levels
};

HiresAddress hires_address(TileInfo tile, uint tile_index, ivec2 coord_fp5)
{
	HiresAddress address;
	address.coord_fp5 = coord_fp5;
	address.clamped = bvec2((tile.flags & TILE_INFO_CLAMP_S_BIT) != 0, (tile.flags & TILE_INFO_CLAMP_T_BIT) != 0);
	address.mode = ivec2(
			hires_address_mode(int(tile.mask_s), address.clamped.x, (tile.flags & TILE_INFO_MIRROR_S_BIT) != 0,
			                   hires_address_extent(int(tile.slo), int(tile.shi))),
			hires_address_mode(int(tile.mask_t), address.clamped.y, (tile.flags & TILE_INFO_MIRROR_T_BIT) != 0,
			                   hires_address_extent(int(tile.tlo), int(tile.thi))));
	address.tile_index = int(tile_index);
	return address;
}

// Clamp one level's unclamped taps x and y and return the per-axis wrap periods
// there, with the clamp tap and period the CPU computed for this tile snapshot
// and level (ADR-0033). Each axis reads its two words after the tap arithmetic, in a
// block of its own: one 16-byte read, or reads before the divisions, keep
// more registers live, and ACO then lowers the occupancy of some states.
// The block conditions are uniform and, for tiles from SetTile, always true.
ivec2 hires_clamped_taps(HiresAddress address, int level, HiresTap x, HiresTap y, out uvec2 phase, out ivec2 period)
{
	int slot = hires_tile_level_slot(address.tile_index, level);
	period = ivec2(1);
	if (address.clamped.x || address.mode.x != HIRES_ADDRESS_CLAMP)
	{
		ivec2 words = ivec2(hires_tile_levels.elems[slot].xy);
		if (address.clamped.x)
			x = hires_clamp_tap(x, hires_level_last(words.x, words.y));
		period.x = hires_level_period(words.x, address.clamped.x);
	}
	if (address.clamped.y || address.mode.y != HIRES_ADDRESS_CLAMP)
	{
		ivec2 words = ivec2(hires_tile_levels.elems[slot].zw);
		if (address.clamped.y)
			y = hires_clamp_tap(y, hires_level_last(words.x, words.y));
		period.y = hires_level_period(words.x, address.clamped.y);
	}
	phase = uvec2(x.phase, y.phase);
	return ivec2(x.base, y.base);
}

ivec2 hires_tap_coord(HiresAddress address, bool native_bilinear)
{
	return address.coord_fp5 + (native_bilinear ? 16 : 0);
}

ivec2 hires_tap_positions(HiresAddress address, int level, bool native_bilinear, bool linear_filter,
                          ivec2 dims, ivec2 orig, out uvec2 phase, out ivec2 period)
{
	ivec2 coord = hires_tap_coord(address, native_bilinear);
	return hires_clamped_taps(address, level,
	                          hires_scaled_tap(coord.x, dims.x, orig.x, linear_filter),
	                          hires_scaled_tap(coord.y, dims.y, orig.y, linear_filter), phase, period);
}

ivec2 hires_address_texels(HiresAddress address, ivec2 period, ivec2 texel, ivec2 level_dims)
{
	return ivec2(
			hires_address_texel(texel.x, level_dims.x, period.x, address.mode.x),
			hires_address_texel(texel.y, level_dims.y, period.y, address.mode.y));
}

ivec2 hires_level_dims(TileInfo tile, int level)
{
	return ivec2(hires_level_dim(int(tile.repl_w), level), hires_level_dim(int(tile.repl_h), level));
}

// Preserve authored RGBA, including alpha on I-format repaints. Recover
// UNORM8 bytes before interpolation, far from any half-byte boundary.
uvec4 hires_bytes(TileInfo tile, ivec2 coord, int level)
{
	return uvec4(round(texelFetch(uHiresTextures[nonuniformEXT(tile.repl_desc_index)], coord, level) * 255.0));
}

uvec4 hires_premultiplied(TileInfo tile, ivec2 coord, int level)
{
	uvec4 c = hires_bytes(tile, coord, level);
	return uvec4(c.rgb * (hires_raw_colour ? 255u : c.a), c.a);
}

// x and y are the level's unclamped bilinear taps (hires_scaled_tap).
uvec4 hires_filtered_fetch_level(TileInfo tile, HiresAddress address, int level, ivec2 level_dims,
                                 HiresTap x, HiresTap y)
{
	uvec2 f;
	ivec2 period;
	ivec2 base = hires_clamped_taps(address, level, x, y, f, period);
	HiresTexelPair px = hires_address_texel_pair(base.x, level_dims.x, period.x, address.mode.x);
	HiresTexelPair py = hires_address_texel_pair(base.y, level_dims.y, period.y, address.mode.y);
	ivec2 p0 = ivec2(px.first, py.first);
	ivec2 p1 = ivec2(px.second, py.second);

	// Keep both Q8 weights until the final normalization. Transparent
	// texels contribute no RGB to a cutout edge.
	uvec4 top = hires_premultiplied(tile, p0, level) * (256u - f.x) +
	            hires_premultiplied(tile, ivec2(p1.x, p0.y), level) * f.x;
	uvec4 bottom = hires_premultiplied(tile, ivec2(p0.x, p1.y), level) * (256u - f.x) +
	               hires_premultiplied(tile, p1, level) * f.x;
	return top * (256u - f.y) + bottom * f.y;
}

// A replaced texture rectangle's taps at one level, clamped to its footprint
// (hires_footprint_taps). footprint holds the native texel bounds
// [lo_s, lo_t, hi_s, hi_t), half-open; clamp_on is false for every other draw.
HiresTap hires_rect_footprint_tap(HiresTap tap, bool clamp_on, int lo_texel, int hi_texel, int level_dim, int orig_dim,
                                  bool linear_filter)
{
	if (!clamp_on)
		return tap;
	return hires_footprint_clamp_tap(tap, hires_footprint_taps(lo_texel, hi_texel, level_dim, orig_dim, linear_filter));
}
#endif

// coord_fp5 is the tile-relative native ST after tile shift and before the
// N64 clamp/mask; replacement addressing applies both in replacement space.
// tile_index is the snapshot index the tile was loaded from. With
// footprint_clamp, every tap is first clamped to the native texels
// [footprint.xy, footprint.zw) of a replaced texture rectangle.
i16x4 sample_hires_replacement_texel_fp5(TileInfo tile, uint tile_index, ivec2 coord_fp5, bool native_bilinear,
                                         bool linear_filter, uint lod
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
                                         , ivec4 footprint, bool footprint_clamp
#endif
                                         )
{
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	ivec2 orig_dims = max(ivec2(tile.repl_orig_w, tile.repl_orig_h), ivec2(1));
	ivec2 repl_dims = hires_level_dims(tile, 0);
	HiresAddress address = hires_address(tile, tile_index, coord_fp5);
	ivec2 coord = hires_tap_coord(address, native_bilinear);

	if (!linear_filter)
	{
		uvec2 phase;
		ivec2 period;
		HiresTap x = hires_rect_footprint_tap(hires_scaled_tap(coord.x, repl_dims.x, orig_dims.x, false), footprint_clamp,
		                                      footprint.x, footprint.z, repl_dims.x, orig_dims.x, false);
		HiresTap y = hires_rect_footprint_tap(hires_scaled_tap(coord.y, repl_dims.y, orig_dims.y, false), footprint_clamp,
		                                      footprint.y, footprint.w, repl_dims.y, orig_dims.y, false);
		ivec2 base = hires_clamped_taps(address, 0, x, y, phase, period);
		return i16x4(hires_bytes(tile, hires_address_texels(address, period, base, repl_dims), 0));
	}

	int max_level = findMSB(uint(max(repl_dims.x, repl_dims.y)));
	lod = min(lod, uint(max_level) << 8);
	int level = int(lod >> 8);
	uint fraction = lod & 255u;
	ivec2 level_dims = hires_level_dims(tile, level);
	HiresTap x = hires_scaled_tap(coord.x, level_dims.x, orig_dims.x, true);
	HiresTap y = hires_scaled_tap(coord.y, level_dims.y, orig_dims.y, true);
	uvec4 c = hires_filtered_fetch_level(tile, address, level, level_dims,
	                                     hires_rect_footprint_tap(x, footprint_clamp, footprint.x, footprint.z,
	                                                              level_dims.x, orig_dims.x, true),
	                                     hires_rect_footprint_tap(y, footprint_clamp, footprint.y, footprint.w,
	                                                              level_dims.y, orig_dims.y, true));
	if (fraction != 0u)
	{
		// An even dimension halves exactly, so its tap needs no division
		// (hires_next_level_tap). The dimensions are per tile, so these
		// branches are uniform for tiles from SetTile.
		ivec2 upper_dims = hires_level_dims(tile, level + 1);
		if ((level_dims.x & 1) == 0)
			x = hires_next_level_tap(x);
		else
			x = hires_scaled_tap(coord.x, upper_dims.x, orig_dims.x, true);
		if ((level_dims.y & 1) == 0)
			y = hires_next_level_tap(y);
		else
			y = hires_scaled_tap(coord.y, upper_dims.y, orig_dims.y, true);
		// x and y are the unclamped taps of this level, so the footprint
		// clamp is applied once, with this level's dimensions.
		uvec4 upper = hires_filtered_fetch_level(tile, address, level + 1, upper_dims,
		                                         hires_rect_footprint_tap(x, footprint_clamp, footprint.x, footprint.z,
		                                                                  upper_dims.x, orig_dims.x, true),
		                                         hires_rect_footprint_tap(y, footprint_clamp, footprint.y, footprint.w,
		                                                                  upper_dims.y, orig_dims.y, true));
		c = uvec4(hires_mip_mix(c.r, upper.r, fraction), hires_mip_mix(c.g, upper.g, fraction),
		          hires_mip_mix(c.b, upper.b, fraction), hires_mip_mix(c.a, upper.a, fraction));
	}

	uint opacity = hires_raw_colour ? 255u << 16 : c.a;
	return i16x4(hires_straight_channel(c.r, opacity), hires_straight_channel(c.g, opacity),
	             hires_straight_channel(c.b, opacity), (c.a + 32768u) >> 16);
#else
	return i16x4(0);
#endif
}

// position is a copy position per axis (hires_copy_subpixel_position,
// hires_copy_line_position) before the native mask.
i16x4 sample_hires_replacement_texel_copy(TileInfo tile, ivec2 position)
{
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	ivec2 orig_dims = max(ivec2(tile.repl_orig_w, tile.repl_orig_h), ivec2(1));
	ivec2 repl_dims = max(ivec2(tile.repl_w, tile.repl_h), ivec2(1));
	position = ivec2(
			hires_copy_remap_position(position.x, tile.mask_s, (tile.flags & TILE_INFO_MIRROR_S_BIT) != 0),
			hires_copy_remap_position(position.y, tile.mask_t, (tile.flags & TILE_INFO_MIRROR_T_BIT) != 0));
	ivec2 coord = ivec2(hires_copy_texel(position.x, repl_dims.x, orig_dims.x),
	                    hires_copy_texel(position.y, repl_dims.y, orig_dims.y));
	return i16x4(hires_bytes(tile, coord, 0));
#else
	return i16x4(0);
#endif
}

int texel_mask_s(TileInfo tile, int s)
{
	if (tile.mask_s != 0)
	{
		int mask = 1 << tile.mask_s;
		if ((tile.flags & TILE_INFO_MIRROR_S_BIT) != 0)
			s ^= max((s & mask) - 1, 0);
		s &= mask - 1;
	}

	return s;
}

ivec2 texel_mask_s_copy(TileInfo tile, int s)
{
	ivec2 multi_s = s + ivec2(0, 1);

	if (tile.mask_s != 0)
	{
		int mask = 1 << tile.mask_s;
		if ((tile.flags & TILE_INFO_MIRROR_S_BIT) != 0)
			multi_s ^= max((multi_s & mask) - 1, 0);
		multi_s &= mask - 1;
	}

	return multi_s;
}

int texel_mask_t(TileInfo tile, int t)
{
	if (tile.mask_t != 0)
	{
		int mask = 1 << tile.mask_t;
		if ((tile.flags & TILE_INFO_MIRROR_T_BIT) != 0)
			t ^= max((t & mask) - 1, 0);
		t &= mask - 1;
	}

	return t;
}

i16x4 convert_rgba16(uint word)
{
	uvec3 rgb = (uvec3(word) >> uvec3(11, 6, 1)) & 31u;
	rgb = (rgb << 3u) | (rgb >> 2u);
	uint alpha = (word & 1u) * 0xffu;
	return i16x4(rgb, alpha);
}

i16x4 convert_ia16(uint word)
{
	uint intensity = word >> 8;
	uint alpha = word & 0xff;
	return i16x4(intensity, intensity, intensity, alpha);
}

i16x4 sample_texel_rgba4(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x >> 1;
	byte_offset &= 0xfff;

	uint shift = (~st.x & 1) * 4;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem8.instances[tmem_instance].elems[index]);
	word = (word >> shift) & 0xf;
	word |= word << 4;
	return i16x4(word);
}

i16x4 sample_texel_ia4(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x >> 1;
	byte_offset &= 0xfff;

	uint shift = (~st.x & 1) * 4;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem8.instances[tmem_instance].elems[index]);
	word = (word >> shift) & 0xf;

	uint intensity = word & 0xe;
	intensity = (intensity << 4) | (intensity << 1) | (intensity >> 2);
	return i16x4(intensity, intensity, intensity, (word & 1) * 0xff);
}

i16x4 sample_texel_ci4(TileInfo tile, uint tmem_instance, uvec2 st, uint pal)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x >> 1;
	byte_offset &= 0xfff;

	uint shift = (~st.x & 1) * 4;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem8.instances[tmem_instance].elems[index]);
	word = (word >> shift) & 0xf;
	word |= pal << 4;
	return i16x4(word);
}

i16x4 sample_texel_ci4_tlut(TileInfo tile, uint tmem_instance, uvec2 st, uint pal, uint lut_offset, uint addr_xor, bool tlut_type)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x >> 1;
	byte_offset &= 0x7ff;

	uint shift = (~st.x & 1) * 4;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem8.instances[tmem_instance].elems[index]);
	word = (word >> shift) & 0xf;
	word |= pal << 4;

	uint lut_entry = (word << 2) + lut_offset;
	lut_entry ^= addr_xor;

	word = uint(tmem16.instances[tmem_instance].elems[0x400 | lut_entry]);
	return tlut_type ? convert_ia16(word) : convert_rgba16(word);
}

i16x4 sample_texel_ci8_tlut(TileInfo tile, uint tmem_instance, uvec2 st, uint lut_offset, uint addr_xor, bool tlut_type)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x;
	byte_offset &= 0x7ff;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem8.instances[tmem_instance].elems[index]);
	uint lut_entry = (word << 2) + lut_offset;
	lut_entry ^= addr_xor;

	word = uint(tmem16.instances[tmem_instance].elems[0x400 | lut_entry]);
	return tlut_type ? convert_ia16(word) : convert_rgba16(word);
}

i16x4 sample_texel_ci32(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0xfff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint word = uint(tmem16.instances[tmem_instance].elems[index]);
	return i16x2(word >> 8, word & 0xff).xyxy;
}

i16x4 sample_texel_ci32_tlut(TileInfo tile, uint tmem_instance, uvec2 st, uint lut_offset, uint addr_xor, bool tlut_type)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0x7ff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint word = uint(tmem16.instances[tmem_instance].elems[index]);
	uint lut_entry = ((word >> 6) & ~3) + lut_offset;
	lut_entry ^= addr_xor;
	word = uint(tmem16.instances[tmem_instance].elems[0x400 | lut_entry]);
	return tlut_type ? convert_ia16(word) : convert_rgba16(word);
}

i16x4 sample_texel_rgba8(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x;
	byte_offset &= 0xfff;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem8.instances[tmem_instance].elems[index]);
	return i16x4(word);
}

i16x4 sample_texel_ia8(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x;
	byte_offset &= 0xfff;

	uint index = byte_offset;
	index ^= (st.y & 1) << 2;
	index ^= 3;

	uint word = uint(tmem8.instances[tmem_instance].elems[index]);
	uint intensity = word >> 4;
	uint alpha = word & 0xf;
	alpha |= alpha << 4;
	intensity |= intensity << 4;
	return i16x4(intensity, intensity, intensity, alpha);
}

i16x4 sample_texel_yuv16(TileInfo tile, uint tmem_instance, uvec2 st, uint chroma_x)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	uint byte_offset_luma = byte_offset + st.x;
	byte_offset_luma &= 0x7ff;

	uint byte_offset_chroma = byte_offset + chroma_x * 2;
	byte_offset_chroma &= 0x7ff;

	uint index_luma = byte_offset_luma;
	index_luma ^= (st.y & 1) << 2;
	index_luma ^= 3;

	uint index_chroma = byte_offset_chroma >> 1;
	index_chroma ^= (st.y & 1) << 1;
	index_chroma ^= 1;

	u8 luma = u8(tmem8.instances[tmem_instance].elems[index_luma | 0x800]);
	u16 chroma = u16(tmem16.instances[tmem_instance].elems[index_chroma]);
	u8 u = u8((chroma >> U16_C(8)) & U16_C(0xff));
	u8 v = u8((chroma >> U16_C(0)) & U16_C(0xff));
	return i16x4(i16(u) - I16_C(0x80), i16(v) - I16_C(0x80), luma, luma);
}

i16x4 sample_texel_rgba16(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0xfff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint word = uint(tmem16.instances[tmem_instance].elems[index]);
	return convert_rgba16(word);
}

i16x4 sample_texel_ia16(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0xfff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint word = uint(tmem16.instances[tmem_instance].elems[index]);
	return convert_ia16(word);
}

i16x4 sample_texel_rgba32(TileInfo tile, uint tmem_instance, uvec2 st)
{
	uint byte_offset = tile.offset + tile.stride * st.y;
	byte_offset += st.x * 2;
	byte_offset &= 0x7ff;

	uint index = byte_offset >> 1;
	index ^= (st.y & 1) << 1;
	index ^= 1;

	uint lower_word = uint(tmem16.instances[tmem_instance].elems[index]);
	uint upper_word = uint(tmem16.instances[tmem_instance].elems[index | 0x400]);
	return i16x4(lower_word >> 8, lower_word & 0xff, upper_word >> 8, upper_word & 0xff);
}

int clamp_and_shift_coord(bool clamp_bit, int coord, int lo, int hi, int shift)
{
	// Clamp 17-bit coordinate to 16-bit coordinate here.
	coord = clamp(coord, -0x8000, 0x7fff);

	if (shift < 11)
		coord >>= shift;
	else
	{
		coord <<= (32 - shift);
		coord >>= 16;
	}

	if (clamp_bit)
	{
		bool clamp_hi = (coord >> 3) >= hi;
		if (clamp_hi)
			coord = (((hi >> 2) - (lo >> 2)) & 0x3ff) << 5;
		else
			coord = max(coord - (lo << 3), 0);
	}
	else
		coord -= lo << 3;

	return coord;
}

int shift_coord(int coord, int lo, int shift)
{
	// Clamp 17-bit coordinate to 16-bit coordinate here.
	coord = clamp(coord, -0x8000, 0x7fff);

	if (shift < 11)
		coord >>= shift;
	else
	{
		coord <<= (32 - shift);
		coord >>= 16;
	}
	coord -= lo << 3;
	return coord;
}

// Tile shift for an ST *delta* (derivative): same scaling as shift_coord,
// without the tile-origin subtraction.
int shift_coord_delta(int coord, int shift)
{
	if (shift < 11)
		coord >>= shift;
	else
	{
		coord <<= (32 - shift);
		coord >>= 16;
	}
	return coord;
}

// The copy pipe reads 4x16 words.
int sample_texture_copy_word(TileInfo tile, uint tmem_instance, ivec2 st, int s_offset, bool tlut, bool tlut_type)
{
	// For non-16bpp TMEM, the lower 32-bits are sampled based on direct 16-bit fetches. There are no shifts applied.
	bool high_word = s_offset < 2;
	bool replicate_8bpp = high_word && tile.size != 2 && !tlut;
	int samp;

	int s_shamt = min(int(tile.size), 2);
	bool large_texel = int(tile.size) == 3;
	int idx_mask = (large_texel || tlut) ? 0x3ff : 0x7ff;

	if (replicate_8bpp)
	{
		// The high word of 8-bpp replication is special in the sense that we sample 8-bpp correctly.
		// Sample the two possible words.
		st.x += 2 * s_offset;
		ivec2 s = texel_mask_s_copy(tile, st.x);
		int t = texel_mask_t(tile, st.y);

		uint tbase = tile.offset + tile.stride * t;
		uvec2 nibble_offset = (tbase * 2 + (s << s_shamt)) & 0x1fffu;
		nibble_offset ^= (t & 1u) * 8u;
		uvec2 index = nibble_offset >> 2u;

		index &= idx_mask;
		int samp0 = int(tmem16.instances[tmem_instance].elems[index.x ^ 1]);
		int samp1 = int(tmem16.instances[tmem_instance].elems[index.y ^ 1]);

		if (tile.size == 1)
		{
			samp0 >>= 8 - 4 * int(nibble_offset.x & 2);
			samp1 >>= 8 - 4 * int(nibble_offset.y & 2);
			samp0 &= 0xff;
			samp1 &= 0xff;
		}
		else if (tile.size == 0)
		{
			samp0 >>= 12 - 4 * int(nibble_offset.x & 3u);
			samp1 >>= 12 - 4 * int(nibble_offset.y & 3u);
			samp0 = (samp0 & 0xf) * 0x11;
			samp1 = (samp1 & 0xf) * 0x11;
		}
		else
		{
			samp0 >>= 8;
			samp1 >>= 8;
		}

		samp = (samp0 << 8) | samp1;
	}
	else
	{
		st.x += s_offset;
		int s = texel_mask_s(tile, st.x);
		int t = texel_mask_t(tile, st.y);

		uint tbase = tile.offset + tile.stride * t;
		uint nibble_offset = (tbase * 2 + (s << s_shamt)) & 0x1fffu;
		nibble_offset ^= (t & 1u) * 8u;

		uint index = nibble_offset >> 2u;
		index &= idx_mask;
		samp = int(tmem16.instances[tmem_instance].elems[index ^ 1]);

		if (tlut)
		{
			if (tile.size == 0)
			{
				samp >>= 12 - 4 * (nibble_offset & 3);
				samp &= 0xf;
				samp |= tile.palette << 4;
				samp <<= 2;
				samp += s_offset;
			}
			else
			{
				samp >>= 8 - 4 * (nibble_offset & 2);
				samp &= 0xff;
				samp <<= 2;
				samp += s_offset;
			}
			samp = int(tmem16.instances[tmem_instance].elems[(samp | 0x400) ^ 1]);
		}
	}

	return samp;
}

#if defined(FB_EFFECT) && FB_EFFECT
#include "fb_effect.h"
#endif

// sub_px counts output subpixels within the native pixel, of
// 1 << sub_scaling_log2 (0 when the draw is snapped to native pixels).
// t_line_step is the draw's per-line T step, and t_origin_bias the texture
// rectangle's T origin rebase (hires_copy_line_position).
int sample_texture_copy(TileInfo tile, uint tmem_instance, ivec2 st, int s_offset, int sub_px,
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
                        int sub_scaling_log2, int t_line_step, int t_origin_bias,
#endif
#if defined(FB_EFFECT) && FB_EFFECT
                        ivec2 fb_sub, int fb_t_line_step,
#endif
                        bool tlut, bool tlut_type)
{
	st.x = shift_coord(st.x, int(tile.slo), int(tile.shift_s));
	st.y = shift_coord(st.y, int(tile.tlo), int(tile.shift_t));

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	if (tile_uses_hires_replacement(tile))
	{
		// interpolate_st_copy collapses dx to the native pixel grid, so S is
		// the native pixel's texel; T is the upscaled row's top edge.
		ivec2 position = ivec2(
				hires_copy_subpixel_position((st.x >> 5) + s_offset, sub_px, sub_scaling_log2),
				hires_copy_line_position(st.y + t_origin_bias, t_line_step, sub_scaling_log2, int(tile.shift_t)));
		i16x4 repl_texel = sample_hires_replacement_texel_copy(tile, position);
		uvec4 repl = uvec4(clamp(ivec4(repl_texel), ivec4(0), ivec4(255)));
		if (global_constants.fb_info.fb_size == 1)
			return int(repl.x);

		return int(((repl.x & 0xf8u) << 8u) |
		           ((repl.y & 0xf8u) << 3u) |
		           ((repl.z & 0xf8u) >> 2u) |
		           ((repl.w != 0u) ? 1u : 0u));
	}
#endif

#if defined(FB_EFFECT) && FB_EFFECT
	int fb_copy_texel;
	if (!tlut && fb_effect_copy(tile, tmem_instance, st, s_offset, fb_sub, fb_t_line_step, fb_copy_texel))
		return fb_copy_texel;
#endif

	st >>= 5;

	int samp;
	if (global_constants.fb_info.fb_size == 0)
	{
		samp = 0;
	}
	else if (global_constants.fb_info.fb_size == 1)
	{
		samp = sample_texture_copy_word(tile, tmem_instance, st, s_offset >> 1, tlut, tlut_type);
		samp >>= 8 - 8 * (s_offset & 1);
		samp &= 0xff;
	}
	else
	{
		samp = sample_texture_copy_word(tile, tmem_instance, st, s_offset, tlut, tlut_type);
	}

	return samp;
}

i16x2 bilinear_3tap(i16x2 t00, i16x2 t10, i16x2 t01, i16x2 t11, ivec2 frac)
{
	int sum_frac = frac.x + frac.y;
	i16x2 t_base = sum_frac >= 32 ? t11 : t00;
	i16x2 flip_frac = i16x2(sum_frac >= 32 ? (32 - frac.yx) : frac);
	i16x2 accum = (t10 - t_base) * flip_frac.x;
	accum += (t01 - t_base) * flip_frac.y;
	accum += I16_C(0x10);
	accum >>= I16_C(5);
	accum += t_base;
	return accum;
}

i16x4 texture_convert_factors(i16x4 texel_in, i16x4 factors)
{
	ivec4 texel = bitfieldExtract(ivec4(texel_in), 0, 9);

	int r = texel.b + ((factors.x * texel.g + 0x80) >> 8);
	int g = texel.b + ((factors.y * texel.r + factors.z * texel.g + 0x80) >> 8);
	int b = texel.b + ((factors.w * texel.r + 0x80) >> 8);
	int a = texel.b;
	return i16x4(r, g, b, a);
}

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
ivec2 hires_point_rectangle_bias(TileInfo tile, ivec2 origin, ivec2 delta_x, ivec2 delta_y)
{
	ivec2 shifted_origin = ivec2(shift_coord(origin.x, int(tile.slo), int(tile.shift_s)),
	                             shift_coord(origin.y, int(tile.tlo), int(tile.shift_t)));
	return ivec2(hires_point_rectangle_origin_bias(shifted_origin.x, delta_x.x, delta_y.x),
	             hires_point_rectangle_origin_bias(shifted_origin.y, delta_x.y, delta_y.y));
}
#endif

i16x4 sample_texture(TileInfo tile, uint tmem_instance, ivec2 st, ivec2 st_ddx, ivec2 st_ddy,
                     bool tlut, bool tlut_type, bool sample_quad, bool mid_texel_state, bool convert_one,
                     bool bilerp, i16x4 conversion_factors, i16x4 prev_cycle
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
                     , ivec2 hires_point_bias, uint hires_tile_index, ivec4 hires_rect_st, bool hires_rect_clamp
#endif
#if defined(FB_EFFECT) && FB_EFFECT
                     , FBEffectSample fb_sample
#endif
                     )
{
	// Replacement addressing applies the clamp and mask in replacement space,
	// so keep the shifted coordinate from before the native clamp.
	ivec2 hires_st_fp5 = ivec2(shift_coord(st.x, int(tile.slo), int(tile.shift_s)),
	                           shift_coord(st.y, int(tile.tlo), int(tile.shift_t)));
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	hires_st_fp5 += hires_point_bias;
#endif
	st.x = clamp_and_shift_coord((tile.flags & TILE_INFO_CLAMP_S_BIT) != 0, st.x, int(tile.slo), int(tile.shi), int(tile.shift_s));
	st.y = clamp_and_shift_coord((tile.flags & TILE_INFO_CLAMP_T_BIT) != 0, st.y, int(tile.tlo), int(tile.thi), int(tile.shift_t));

	ivec2 frac;
	if (sample_quad || tlut)
		frac = st & 31;
	else
		frac = ivec2(0);

	int sum_frac = frac.x + frac.y;
	st >>= 5;

	int s0 = texel_mask_s(tile, st.x);
	int t0 = texel_mask_t(tile, st.y);
	int s1 = texel_mask_s(tile, st.x + 1);
	int t1 = texel_mask_t(tile, st.y + 1);

	// Very specific weird logic going on with t0 and t1.
	int tdiff = max(t1 - t0, -255);
	t1 = (t0 & 0xff) + tdiff;
	t0 &= 0xff;

	i16x4 t_base, t10, t01, t11;
	bool mid_texel = all(bvec4(mid_texel_state, bilerp, equal(frac, ivec2(0x10))));

	bool upper_lut = sum_frac >= 0x20;
	if (mid_texel)
	{
		// Ensure we sample all 4 texels.
		sum_frac = 0;
	}

	bool yuv = tile.fmt == TEXTURE_FORMAT_YUV;
	ivec2 base_st = sum_frac >= 0x20 ? ivec2(s1, t1) : ivec2(s0, t0);
	int chroma_frac = ((s0 & 1) << 4) | (frac.x >> 1);

#if defined(FB_EFFECT) && FB_EFFECT
	// The instance each tap reads: the native texels, or the upscaled sample
	// of the picture the tap falls on.
	uint tap_base = tmem_instance;
	uint tap_10 = tmem_instance;
	uint tap_01 = tmem_instance;
	uint tap_11 = tmem_instance;
	FBEffectTaps fb_taps;
	fb_taps.instance00 = tmem_instance;
	if (!yuv && fb_effect_taps(tile, tmem_instance, fb_sample, sample_quad, tlut, mid_texel_state && bilerp, fb_taps))
	{
		s0 = fb_taps.st0.x;
		t0 = fb_taps.st0.y;
		s1 = fb_taps.st1.x;
		t1 = fb_taps.st1.y;
		frac = fb_taps.frac;
		sum_frac = frac.x + frac.y;
		upper_lut = sum_frac >= 0x20;
		mid_texel = mid_texel_state && bilerp && all(equal(frac, ivec2(0x10)));
		if (mid_texel)
			sum_frac = 0;
		base_st = sum_frac >= 0x20 ? ivec2(s1, t1) : ivec2(s0, t0);
		tap_base = sum_frac >= 0x20 ? fb_taps.instance11 : fb_taps.instance00;
		tap_10 = fb_taps.instance10;
		tap_01 = fb_taps.instance01;
		tap_11 = fb_taps.instance11;
	}
#define TAP_BASE tap_base
#define TAP_10 tap_10
#define TAP_01 tap_01
#define TAP_11 tap_11
#else
#define TAP_BASE tmem_instance
#define TAP_10 tmem_instance
#define TAP_01 tmem_instance
#define TAP_11 tmem_instance
#endif

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	bool replaced = tile_uses_hires_replacement(tile);
	if (replaced)
	{
		bool hires_linear = hires_filter_mode() != HIRES_FILTER_NEAREST;

		// Replacement-texel footprint of one output pixel, from the
		// screen-space ST derivatives. Drives the mip selection that keeps
		// minified replacements (repl much denser than the native art the
		// scene was authored against) from aliasing into speckle.
		uint hires_lod = 0u;
		if (hires_filter_mode() == HIRES_FILTER_TRILINEAR)
		{
			ivec2 ddx = ivec2(
					shift_coord_delta(st_ddx.x, int(tile.shift_s)),
					shift_coord_delta(st_ddx.y, int(tile.shift_t)));
			ivec2 ddy = ivec2(
					shift_coord_delta(st_ddy.x, int(tile.shift_s)),
					shift_coord_delta(st_ddy.y, int(tile.shift_t)));
			uvec2 delta = uvec2(max(abs(ddx), abs(ddy)));
			hires_lod = max(hires_lod_q8(delta.x, uint(tile.repl_w), max(uint(tile.repl_orig_w), 1u)),
			                hires_lod_q8(delta.y, uint(tile.repl_h), max(uint(tile.repl_orig_h), 1u)));
		}

		// A replaced texture rectangle's footprint, in this tile's native
		// texels: hires_rect_st holds the smallest and largest S and T of its
		// native samples (tex_rect_replaced_clamp.h), shifted here as the
		// coordinate is. shift_coord is monotonic except where a coordinate
		// wraps 16 bits, so order the two ends again.
		ivec4 footprint = ivec4(0);
		if (hires_rect_clamp)
		{
			ivec2 lo = ivec2(shift_coord(hires_rect_st.x, int(tile.slo), int(tile.shift_s)),
			                 shift_coord(hires_rect_st.y, int(tile.tlo), int(tile.shift_t)));
			ivec2 hi = ivec2(shift_coord(hires_rect_st.z, int(tile.slo), int(tile.shift_s)),
			                 shift_coord(hires_rect_st.w, int(tile.tlo), int(tile.shift_t)));
			ivec2 lo_fp5 = min(lo, hi);
			ivec2 hi_fp5 = max(lo, hi);
			footprint = ivec4(hires_footprint_lo_texel(lo_fp5.x), hires_footprint_lo_texel(lo_fp5.y),
			                  hires_footprint_hi_texel(hi_fp5.x, sample_quad),
			                  hires_footprint_hi_texel(hi_fp5.y, sample_quad));
		}

		t_base = sample_hires_replacement_texel_fp5(tile, hires_tile_index, hires_st_fp5, sample_quad, hires_linear,
		                                             hires_lod, footprint, hires_rect_clamp);

		yuv = false;
		// Replacement texels are already continuous RGBA filtered at the
		// replacement resolution; running the N64 quad filter on top
		// re-samples that signal at native-texel spacing and aliases into
		// dashes under minification. Direct-sample for TLUT draws too:
		// the TLUT bilinear footprint path (sample_quad || tlut) below
		// would combine the unsampled t10/t01, so clear tlut as well and
		// zero frac AND sum_frac; the result is exactly t_base.
		sample_quad = false;
		mid_texel = false;
		tlut = false;
		frac = ivec2(0);
		sum_frac = 0;
	}
	else
#endif
	if (tlut)
	{
		if (!sample_quad)
		{
			// Weird mode where we sample a bilinear footprint with the 4 banks of TLUT instead.
			// Force the footprint to be sampled, but adjust the input coordinates instead.
			base_st = ivec2(s0, t0);
			s1 = s0;
			t1 = t0;
#if defined(FB_EFFECT) && FB_EFFECT
			tap_base = fb_taps.instance00;
			tap_10 = tap_base;
			tap_01 = tap_base;
			tap_11 = tap_base;
#endif
		}

		switch (int(tile.fmt))
		{
		case TEXTURE_FORMAT_RGBA:
		case TEXTURE_FORMAT_CI:
		case TEXTURE_FORMAT_IA:
		case TEXTURE_FORMAT_I:
		{
			// For TLUT, entries in the LUT are duplicated and we must make sure that we sample 3 different banks
			// when we look up the TLUT entry. In normal situations, this is irrelevant, but we're trying to be accurate here.
			bool upper = sum_frac >= 0x20;
			uint addr_xor = upper_lut ? 2 : 1;

			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_ci4_tlut(tile, TAP_BASE, base_st, tile.palette, upper ? 3 : 0, addr_xor, tlut_type);
				if (bilerp)
				{
					t10 = sample_texel_ci4_tlut(tile, TAP_10, ivec2(s1, t0), tile.palette, 1, addr_xor,
					                            tlut_type);
					t01 = sample_texel_ci4_tlut(tile, TAP_01, ivec2(s0, t1), tile.palette, 2, addr_xor,
					                            tlut_type);
				}
				if (mid_texel)
				{
					t11 = sample_texel_ci4_tlut(tile, TAP_11, ivec2(s1, t1), tile.palette, 3, addr_xor,
					                            tlut_type);
				}
				break;

			case 1:
				t_base = sample_texel_ci8_tlut(tile, TAP_BASE, base_st, upper ? 3 : 0, addr_xor, tlut_type);
				if (bilerp)
				{
					t10 = sample_texel_ci8_tlut(tile, TAP_10, ivec2(s1, t0), 1, addr_xor, tlut_type);
					t01 = sample_texel_ci8_tlut(tile, TAP_01, ivec2(s0, t1), 2, addr_xor, tlut_type);
				}
				if (mid_texel)
					t11 = sample_texel_ci8_tlut(tile, TAP_11, ivec2(s1, t1), 3, addr_xor, tlut_type);
				break;

			default:
				t_base = sample_texel_ci32_tlut(tile, TAP_BASE, base_st, upper ? 3 : 0, addr_xor, tlut_type);
				if (bilerp)
				{
					t10 = sample_texel_ci32_tlut(tile, TAP_10, ivec2(s1, t0), 1, addr_xor, tlut_type);
					t01 = sample_texel_ci32_tlut(tile, TAP_01, ivec2(s0, t1), 2, addr_xor, tlut_type);
				}
				if (mid_texel)
					t11 = sample_texel_ci32_tlut(tile, TAP_11, ivec2(s1, t1), 3, addr_xor, tlut_type);
				break;
			}
			break;
		}
		}
	}
	else
	{
		switch (int(tile.fmt))
		{
		case TEXTURE_FORMAT_RGBA:
			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_rgba4(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba4(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_rgba4(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba4(tile, TAP_11, ivec2(s1, t1));
				break;

			case 1:
				t_base = sample_texel_rgba8(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba8(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_rgba8(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba8(tile, TAP_11, ivec2(s1, t1));
				break;

			case 2:
				t_base = sample_texel_rgba16(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba16(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_rgba16(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba16(tile, TAP_11, ivec2(s1, t1));
				break;

			case 3:
				t_base = sample_texel_rgba32(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba32(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_rgba32(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba32(tile, TAP_11, ivec2(s1, t1));
				break;
			}
			break;

		case TEXTURE_FORMAT_YUV:
		{
			uint chroma_x0 = s0 >> 1;
			uint chroma_x1 = (s1 + (s1 - s0)) >> 1;

			// Only implement 16bpp for now. It's the only one that gives meaningful results.
			t_base = sample_texel_yuv16(tile, TAP_BASE, ivec2(s0, t0), chroma_x0);
			if (sample_quad)
			{
				t10 = sample_texel_yuv16(tile, TAP_10, ivec2(s1, t0), chroma_x1);
				t01 = sample_texel_yuv16(tile, TAP_01, ivec2(s0, t1), chroma_x0);
				t11 = sample_texel_yuv16(tile, TAP_11, ivec2(s1, t1), chroma_x1);
			}
			break;
		}

		case TEXTURE_FORMAT_CI:
			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_ci4(tile, TAP_BASE, base_st, tile.palette);
				if (sample_quad)
				{
					t10 = sample_texel_ci4(tile, TAP_10, ivec2(s1, t0), tile.palette);
					t01 = sample_texel_ci4(tile, TAP_01, ivec2(s0, t1), tile.palette);
				}
				if (mid_texel)
					t11 = sample_texel_ci4(tile, TAP_11, ivec2(s1, t1), tile.palette);
				break;

			case 1:
				t_base = sample_texel_rgba8(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba8(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_rgba8(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba8(tile, TAP_11, ivec2(s1, t1));
				break;

			default:
				t_base = sample_texel_ci32(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ci32(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_ci32(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ci32(tile, TAP_11, ivec2(s1, t1));
				break;
			}
			break;

		case TEXTURE_FORMAT_IA:
			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_ia4(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ia4(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_ia4(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ia4(tile, TAP_11, ivec2(s1, t1));
				break;

			case 1:
				t_base = sample_texel_ia8(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ia8(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_ia8(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ia8(tile, TAP_11, ivec2(s1, t1));
				break;

			case 2:
				t_base = sample_texel_ia16(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ia16(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_ia16(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ia16(tile, TAP_11, ivec2(s1, t1));
				break;

			case 3:
				t_base = sample_texel_ci32(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ci32(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_ci32(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ci32(tile, TAP_11, ivec2(s1, t1));
				break;
			}
			break;

		case TEXTURE_FORMAT_I:
			switch (int(tile.size))
			{
			case 0:
				t_base = sample_texel_rgba4(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba4(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_rgba4(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba4(tile, TAP_11, ivec2(s1, t1));
				break;

			case 1:
				t_base = sample_texel_rgba8(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_rgba8(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_rgba8(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_rgba8(tile, TAP_11, ivec2(s1, t1));
				break;

			default:
				t_base = sample_texel_ci32(tile, TAP_BASE, base_st);
				if (sample_quad)
				{
					t10 = sample_texel_ci32(tile, TAP_10, ivec2(s1, t0));
					t01 = sample_texel_ci32(tile, TAP_01, ivec2(s0, t1));
				}
				if (mid_texel)
					t11 = sample_texel_ci32(tile, TAP_11, ivec2(s1, t1));
				break;
			}
			break;
		}
	}

	i16x4 accum;

	// This is esoteric gibberish for the most part ...

	// Basic ideas seem to be:
	// - If mid_texel is enabled and we end up sampling center pixel, replace any 3-tap bilinear with 4-tap average.
	// - If YUV is used, filtering is separate for RG (chroma) and BA (luma) channels. Upper / Mid signals are separate.
	// - For YUV, sampling without bilerp with sample_quad means picking either t00 or t11, the base texel of any 3-tap bilerp plane.
	//   Chroma and Luma planes are selected separately.
	//   Then, the texel is converted.
	// - If convert_one + sample_quad + bilerp is used, a whack mode is entered where the conversion factors are dynamic.
	//   This also needs to handle variants of MID / YUV.

	if (convert_one)
	{
		// bilerp + convert_one path. !bilerp + convert_one path is trivial and does not require sampling at all.
		// It is handled outside.

		ivec4 prev_sext = bitfieldExtract(ivec4(prev_cycle), 0, 9);
		if (sample_quad)
		{
			bool mid_rg = yuv ? all(bvec3(mid_texel_state, equal(ivec2(chroma_frac, frac.y), ivec2(0x10)))) : mid_texel;
			bool mid_ba = mid_texel;

			bool upper_ba = sum_frac >= 32;
			bool upper_rg = yuv ? ((chroma_frac + frac.y) >= 32 && !mid_rg) : upper_ba;

			ivec2 factors_rg = upper_rg ? prev_sext.gr : prev_sext.rg;
			ivec2 factors_ba = upper_ba ? prev_sext.gr : prev_sext.rg;

			// t11 vs t00 selection is already done for non-YUV. YUV needs to defer here.

			ivec2 converted_rg, converted_ba;
			if (mid_rg)
			{
				converted_rg = factors_rg.r * (t01.rg - t11.rg) +
				               factors_rg.g * (t10.rg - t11.rg) +
				               ((t_base.rg - t11.rg) << 6) + 0x80;
			}
			else
			{
				ivec2 base_rg = upper_rg && yuv ? t11.xy : t_base.xy;
				converted_rg = factors_rg.r * (t10.xy - base_rg) + factors_rg.g * (t01.xy - base_rg) + 0x80;
			}

			if (mid_ba)
			{
				converted_ba = factors_ba.r * (t01.ba - t11.ba) +
				               factors_ba.g * (t10.ba - t11.ba) +
				               ((t_base.ba - t11.ba) << 6) + 0x80;
			}
			else
			{
				ivec2 base_ba = upper_ba && yuv ? t11.zw : t_base.zw;
				converted_ba = factors_ba.r * (t10.zw - base_ba) + factors_ba.g * (t01.zw - base_ba) + 0x80;
			}

			ivec4 converted = ivec4(converted_rg, converted_ba);
			converted >>= 8;
			converted += prev_sext.b;
			accum = i16x4(converted);
		}
		else
			accum = i16x4(prev_sext.bbbb);
	}
	else if (yuv)
	{
		if (sample_quad)
		{
			i16x2 accum_chroma;
			i16x2 accum_luma;

			if (bilerp)
			{
				bool mid_chroma = all(bvec3(mid_texel_state, equal(ivec2(chroma_frac, frac.y), ivec2(0x10))));
				if (mid_chroma)
					accum_chroma = (t_base.xy + t10.xy + t11.xy + t01.xy + I16_C(2)) >> I16_C(2);
				else
					accum_chroma = bilinear_3tap(t_base.xy, t10.xy, t01.xy, t11.xy, ivec2(chroma_frac, frac.y));

				if (mid_texel)
					accum_luma = (t_base.zw + t10.zw + t11.zw + t01.zw + I16_C(2)) >> I16_C(2);
				else
					accum_luma = bilinear_3tap(t_base.zw, t10.zw, t01.zw, t11.zw, frac);
			}
			else
			{
				// Weird path. Seems to pick either t00 or t11 for purposes of nearest.
				// Bilinear footprint path, except it's not doing bilinear path.
				accum_luma = frac.x + frac.y >= 32 ? t11.zw : t_base.zw;
				accum_chroma = chroma_frac + frac.y >= 32 ? t11.xy : t_base.xy;
			}

			accum = i16x4(accum_chroma, accum_luma);
		}
		else
			accum = t_base;
	}
	else if (mid_texel)
	{
		accum = (t_base + t01 + t10 + t11 + I16_C(2)) >> I16_C(2);
	}
	else if (bilerp && (sample_quad || tlut))
	{
		i16x2 flip_frac = i16x2(sum_frac >= 32 ? (32 - frac.yx) : frac);
		accum = (t10 - t_base) * flip_frac.x;
		accum += (t01 - t_base) * flip_frac.y;
		accum += I16_C(0x10);
		accum >>= I16_C(5);
		accum += t_base;
	}
	else
		accum = t_base;

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	// Replacement texels are already RGBA; shade_pixel applies their conversion rule.
	if (replaced)
		return accum;
#endif

	// If we don't spend math on bilerp for this cycle, we get conversion instead.
	// This happens regardless of convert_one. Convert_one in cycle 1 only means we take the
	// previous texel cycle and perform some math on it.

	if (!bilerp && !convert_one)
		accum = texture_convert_factors(accum, conversion_factors);

	return accum;
}

void compute_lod_2cycle(inout uint tile0, inout uint tile1, out i16 lod_frac, uint max_level, int min_lod,
                        ivec2 st, ivec2 st_dx, ivec2 st_dy,
                        bool perspective_overflow, bool tex_lod_en, bool sharpen_tex_en, bool detail_tex_en)
{
	bool magnify = false;
	bool distant = false;

	uint tile_offset = 0;

	if (perspective_overflow)
	{
		distant = true;
		lod_frac = i16(0xff);
	}
	else
	{
		ivec2 dx = st_dx - st;
		// Kinda abs, except it's 1 less than expected if negative.
		dx ^= dx >> 31;
		ivec2 dy = st_dy - st;
		// Kinda abs, except it's 1 less than expected if negative.
		dy ^= dy >> 31;

		ivec2 max_d2 = max(dx, dy);
		int max_d = max(max_d2.x, max_d2.y);

		if (max_d >= 0x4000)
		{
			distant = true;
			lod_frac = i16(0xff);
			tile_offset = max_level;
		}
		else if (max_d < 32) // LOD < 0
		{
			distant = max_level == 0u;
			magnify = true;

			if (!sharpen_tex_en && !detail_tex_en)
				lod_frac = i16(distant ? 0xff : 0);
			else
				lod_frac = i16((max(min_lod, max_d) << 3) + (sharpen_tex_en ? -0x100 : 0));
		}
		else
		{
			int mip_base = max(findMSB(max_d >> 5), 0);
			distant = mip_base >= max_level;

			if (distant && !sharpen_tex_en && !detail_tex_en)
			{
				lod_frac = i16(0xff);
			}
			else
			{
				lod_frac = i16(((max_d << 3) >> mip_base) & 0xff);
				tile_offset = mip_base;
			}
		}
	}

	if (tex_lod_en)
	{
		if (distant)
			tile_offset = max_level;

		if (!detail_tex_en)
		{
			tile0 = (tile0 + tile_offset) & 7u;
			if (distant || (!sharpen_tex_en && magnify))
				tile1 = tile0;
			else
				tile1 = (tile0 + 1) & 7;
		}
		else
		{
			tile1 = (tile0 + tile_offset + ((distant || magnify) ? 1 : 2)) & 7u;
			tile0 = (tile0 + tile_offset + (magnify ? 0 : 1)) & 7u;
		}
	}
}

#endif
