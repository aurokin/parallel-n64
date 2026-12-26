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

#ifndef SHADING_H_
#define SHADING_H_

#ifdef RASTERIZER_SPEC_CONSTANT
const int SCALING_LOG2 = (STATIC_STATE_FLAGS >> RASTERIZATION_UPSCALING_LOG2_BIT_OFFSET) & 3;
const int SCALING_FACTOR = 1 << SCALING_LOG2;
#endif

#include "coverage.h"
#include "interpolation.h"
#include "perspective.h"
#include "texture.h"
#include "tex_rect_edge_clamp.h"
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
#include "tex_rect_replaced_clamp.h"
#endif
#include "dither.h"
#include "combiner.h"

bool shade_pixel(int x, int y, uint primitive_index, out ShadedData shaded)
{
	SpanInfoOffsets span_offsets = load_span_offsets(primitive_index);
	if ((y < (SCALING_FACTOR * span_offsets.ylo)) || (y > (span_offsets.yhi * SCALING_FACTOR + (SCALING_FACTOR - 1))))
		return false;

	uint setup_flags = uint(triangle_setup.elems[primitive_index].flags);
	// Upscaled samples per step of the grid the draw is shaded on, log2: a
	// snapped draw is shaded per native pixel, on its native span (span_setup.comp).
	int shade_grid_log2 = 0;
#if defined(FB_EFFECT) && FB_EFFECT
	// Coverage keeps the snap; a picture is still sampled per subsample.
	const ivec2 unsnapped_pos = ivec2(x, y);
#endif
	if (SCALING_FACTOR > 1)
	{
		if ((setup_flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) != 0u)
		{
			shade_grid_log2 = SCALING_LOG2;
			x &= ~(SCALING_FACTOR - 1);
			y &= ~(SCALING_FACTOR - 1);
		}
	}

	SpanSetup span_setup = load_span_setup(SCALING_FACTOR * span_offsets.offset + (y - SCALING_FACTOR * span_offsets.ylo));
	if (span_setup.valid_line == U16_C(0))
		return false;

	uint setup_tile = uint(triangle_setup.elems[primitive_index].tile);
	AttributeSetup attr = load_attribute_setup(primitive_index);

	uvec4 states = uvec4(state_indices.elems[primitive_index].static_depth_tmem);
	uint static_state_index = states.x;
	uint tmem_instance_index = states.z;
#if defined(FB_EFFECT) && FB_EFFECT
	tmem_instance_index *= uint(FB_EFFECT_NUM_SLICES);
#endif

	StaticRasterizationState static_state = load_static_rasterization_state(static_state_index);
	uint static_state_flags = static_state.flags;
	int static_state_dither = static_state.dither;
	u8x4 combiner_inputs_rgb0 = static_state.combiner_inputs_rgb0;
	u8x4 combiner_inputs_alpha0 = static_state.combiner_inputs_alpha0;
	u8x4 combiner_inputs_rgb1 = static_state.combiner_inputs_rgb1;
	u8x4 combiner_inputs_alpha1 = static_state.combiner_inputs_alpha1;

#ifdef RASTERIZER_SPEC_CONSTANT
	if ((STATIC_STATE_FLAGS & RASTERIZATION_USE_SPECIALIZATION_CONSTANT_BIT) != 0)
	{
		static_state_flags = STATIC_STATE_FLAGS;
		static_state_dither = DITHER;

		combiner_inputs_rgb0.x = u8(COMBINER_INPUT_RGB0_MULADD);
		combiner_inputs_rgb0.y = u8(COMBINER_INPUT_RGB0_MULSUB);
		combiner_inputs_rgb0.z = u8(COMBINER_INPUT_RGB0_MUL);
		combiner_inputs_rgb0.w = u8(COMBINER_INPUT_RGB0_ADD);

		combiner_inputs_alpha0.x = u8(COMBINER_INPUT_ALPHA0_MULADD);
		combiner_inputs_alpha0.y = u8(COMBINER_INPUT_ALPHA0_MULSUB);
		combiner_inputs_alpha0.z = u8(COMBINER_INPUT_ALPHA0_MUL);
		combiner_inputs_alpha0.w = u8(COMBINER_INPUT_ALPHA0_ADD);

		combiner_inputs_rgb1.x = u8(COMBINER_INPUT_RGB1_MULADD);
		combiner_inputs_rgb1.y = u8(COMBINER_INPUT_RGB1_MULSUB);
		combiner_inputs_rgb1.z = u8(COMBINER_INPUT_RGB1_MUL);
		combiner_inputs_rgb1.w = u8(COMBINER_INPUT_RGB1_ADD);

		combiner_inputs_alpha1.x = u8(COMBINER_INPUT_ALPHA1_MULADD);
		combiner_inputs_alpha1.y = u8(COMBINER_INPUT_ALPHA1_MULSUB);
		combiner_inputs_alpha1.z = u8(COMBINER_INPUT_ALPHA1_MUL);
		combiner_inputs_alpha1.w = u8(COMBINER_INPUT_ALPHA1_ADD);
	}
#endif

	// This is a great case for specialization constants.
	bool tlut = (static_state_flags & RASTERIZATION_TLUT_BIT) != 0;
	bool tlut_type = (static_state_flags & RASTERIZATION_TLUT_TYPE_BIT) != 0;
	bool sample_quad = (static_state_flags & RASTERIZATION_SAMPLE_MODE_BIT) != 0;
	bool cvg_times_alpha = (static_state_flags & RASTERIZATION_CVG_TIMES_ALPHA_BIT) != 0;
	bool alpha_cvg_select = (static_state_flags & RASTERIZATION_ALPHA_CVG_SELECT_BIT) != 0;
	bool perspective = (static_state_flags & RASTERIZATION_PERSPECTIVE_CORRECT_BIT) != 0;
	bool tex_lod_en = (static_state_flags & RASTERIZATION_TEX_LOD_ENABLE_BIT) != 0;
	bool sharpen_lod_en = (static_state_flags & RASTERIZATION_SHARPEN_LOD_ENABLE_BIT) != 0;
	bool detail_lod_en = (static_state_flags & RASTERIZATION_DETAIL_LOD_ENABLE_BIT) != 0;
	bool aa_enable = (static_state_flags & RASTERIZATION_AA_BIT) != 0;
	bool multi_cycle = (static_state_flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0;
	bool interlace_en = (static_state_flags & RASTERIZATION_INTERLACE_FIELD_BIT) != 0;
	bool fill_en = (static_state_flags & RASTERIZATION_FILL_BIT) != 0;
	bool copy_en = (static_state_flags & RASTERIZATION_COPY_BIT) != 0;
	bool alpha_test = (static_state_flags & RASTERIZATION_ALPHA_TEST_BIT) != 0;
	bool alpha_test_dither = (static_state_flags & RASTERIZATION_ALPHA_TEST_DITHER_BIT) != 0;
	bool mid_texel = (static_state_flags & RASTERIZATION_SAMPLE_MID_TEXEL_BIT) != 0;
	bool uses_texel0 = (static_state_flags & RASTERIZATION_USES_TEXEL0_BIT) != 0;
	bool uses_texel1 = (static_state_flags & RASTERIZATION_USES_TEXEL1_BIT) != 0;
	bool reads_next_pixel = (static_state_flags & RASTERIZATION_USES_PIPELINED_TEXEL1_BIT) != 0;
	bool uses_pipelined_texel1 = reads_next_pixel && !multi_cycle;
	bool uses_next_texel0 = reads_next_pixel && multi_cycle;
	bool uses_lod = (static_state_flags & RASTERIZATION_USES_LOD_BIT) != 0;
	bool convert_one = (static_state_flags & RASTERIZATION_CONVERT_ONE_BIT) != 0;
	bool bilerp0 = (static_state_flags & RASTERIZATION_BILERP_0_BIT) != 0;
	bool bilerp1 = (static_state_flags & RASTERIZATION_BILERP_1_BIT) != 0;

	if ((static_state_flags & RASTERIZATION_NEED_NOISE_BIT) != 0)
		reseed_noise(x, y, primitive_index + global_constants.fb_info.base_primitive_index);

	bool flip = (setup_flags & TRIANGLE_SETUP_FLIP_BIT) != 0;

	if (copy_en)
	{
		bool valid = x >= span_setup.start_x && x <= span_setup.end_x;
		if (!valid)
			return false;

		uint tile0 = uint(setup_tile) & 7u;
		uint tile_info_index0 = uint(state_indices.elems[primitive_index].tile_infos[tile0]);
		TileInfo tile_info0 = load_tile_info(tile_info_index0);

		// An unsnapped texture rectangle that copies native texels takes T at
		// its native line, as it already takes S at its native pixel
		// (tex_rect_edge_clamp.h). A replaced tile keeps the upscaled row's T:
		// the replacement path resolves T detail past the native grid from it.
		SpanSetup copy_span = span_setup;
		if (SCALING_FACTOR > 1 && (setup_flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) == 0u &&
		    (uint(state_indices.elems[primitive_index].other.x) & INSTANCE_TEX_RECT_BIT) != 0u)
		{
			bool native_row_t = true;
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
			native_row_t = !tile_uses_hires_replacement(tile_info0);
#endif
			if (native_row_t)
				copy_span.stzw.y = tex_rect_copy_native_row_t(int(triangle_setup.elems[primitive_index].yh),
				                                              attr.stzw.y, attr.dstzw_de.y, y);
		}

		ivec2 st;
		int s_offset;
		interpolate_st_copy(copy_span, attr.dstzw_dx, x, perspective, flip, st, s_offset);

		// interpolate_st_copy collapses dx to the native pixel grid, so an
		// unsnapped (replacement-exempted) copy rect still steps S one whole
		// native texel per native pixel. Recover the sub-native remainder of
		// the same dx counter so the replacement path can resolve S detail
		// past the native grid. A snapped rect samples once per native
		// pixel, so its replacement centres on the native pixel (k = 1).
		int sub_px = 0;
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		int sub_scaling_log2 = 0;
		if (SCALING_FACTOR > 1 && (setup_flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) == 0u)
		{
			int dxu = flip ? (x - span_setup.start_x) : (span_setup.end_x - x);
			sub_px = dxu & (SCALING_FACTOR - 1);
			sub_scaling_log2 = SCALING_LOG2;
		}
#endif

#ifdef RASTERIZER_SPEC_CONSTANT
		if ((STATIC_STATE_FLAGS & RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT) != 0)
		{
			tile_info0.fmt = u8(TEX_FMT);
			tile_info0.size = u8(TEX_SIZE);
		}
#endif
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		int t_origin_bias = 0;
		if (!perspective && (setup_tile & TRIANGLE_SETUP_TILE_HIRES_TEX_RECT_BIT) != 0u)
			t_origin_bias = hires_point_rectangle_bias(tile_info0, attr.stzw.xy >> 16,
			                                           ivec2(0), ivec2(0, attr.dstzw_de.y)).y;
#endif
		int texel0 = sample_texture_copy(tile_info0, tmem_instance_index, st, s_offset, sub_px,
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		                                 sub_scaling_log2, attr.dstzw_de.y, t_origin_bias,
#endif
#if defined(FB_EFFECT) && FB_EFFECT
		                                 unsnapped_pos & (SCALING_FACTOR - 1), attr.dstzw_de.y,
#endif
		                                 tlut, tlut_type);
		shaded.z_dith = texel0;
		shaded.coverage_count = U8_C(COVERAGE_COPY_BIT);

		if (alpha_test && global_constants.fb_info.fb_size == 2 && (texel0 & 1) == 0)
			return false;

		return true;
	}
	else if (fill_en)
	{
		shaded.coverage_count = U8_C(COVERAGE_FILL_BIT);
		return x >= span_setup.start_x && x <= span_setup.end_x;
	}

	// A replaced rectangle whose snap was lifted takes its texels per upscaled
	// sample, but the coverage of its native pixel (span_setup.comp).
	int coverage_grid_log2 = shade_grid_log2;
	if (SCALING_FACTOR > 1 &&
	    setup_tile_is_lifted_rectangle(uint(triangle_setup.elems[primitive_index].tile)))
		coverage_grid_log2 = SCALING_LOG2;
	int coverage = compute_coverage(u16x4(uvec4(span_setup.xleft) >> coverage_grid_log2),
	                                u16x4(uvec4(span_setup.xright) >> coverage_grid_log2),
	                                x >> coverage_grid_log2);

	// There is no way we can gain coverage here.
	// Reject work as fast as possible.
	if (coverage == 0)
		return false;

	int coverage_count = bitCount(coverage);

	// If we're not using AA, only the first coverage bit is relevant.
	if (!aa_enable && (coverage & 1) == 0)
		return false;

	DerivedSetup derived = load_derived_setup(primitive_index);

	int dx = x - span_setup.interpolation_base_x;
	int interpolation_direction = flip ? 1 : -1;

	// Interpolate attributes.
	u8x4 shade = interpolate_rgba(span_setup.rgba, attr.drgba_dx, attr.drgba_dy,
	                              dx, coverage);

	ivec2 st, st_dx, st_dy;
	int z;
	bool perspective_overflow = false;

	int tex_interpolation_direction = interpolation_direction;
	if (SCALING_FACTOR > 1 && uses_lod)
		if ((setup_flags & TRIANGLE_SETUP_NATIVE_LOD_BIT) != 0)
			tex_interpolation_direction *= SCALING_FACTOR;

	bool st_derivatives = uses_lod;
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	// Hi-res trilinear needs ST derivatives even when the draw itself does
	// not use N64 LOD; only pay for them when a sampled tile is replaced.
	if (!uses_lod && hires_filter_mode() == HIRES_FILTER_TRILINEAR)
	{
		if (uses_texel0)
			st_derivatives = tile_uses_hires_replacement(
					load_tile_info(uint(state_indices.elems[primitive_index].tile_infos[uint(setup_tile) & 7u])));
		if (!st_derivatives && uses_texel1)
			st_derivatives = tile_uses_hires_replacement(
					load_tile_info(uint(state_indices.elems[primitive_index].tile_infos[(uint(setup_tile) + 1u) & 7u])));
	}
#endif

	// Texture coordinates are interpolated from tex_stzw at tex_dx: the
	// sample's own, except where the edge clamp moves an upscaled texture
	// rectangle's sample back onto its native footprint (tex_rect_edge_clamp.h).
	ivec4 tex_stzw = span_setup.stzw;
	int tex_dx = dx;
#if defined(FB_EFFECT) && FB_EFFECT
	// A rectangle samples a picture from its native sample plus the way to the
	// subsample, so that strips meet and a snapped rectangle is as sharp as an
	// unsnapped one (fb_effect.h). native_* interpolate the native sample.
	FBEffectSample fb_sample = FBEffectSample(ivec2(0), ivec2(0), FB_EFFECT_TRIANGLE);
	ivec4 native_stzw = span_setup.stzw;
	int native_dx = dx;
	if ((uint(state_indices.elems[primitive_index].other.x) & INSTANCE_TEX_RECT_BIT) != 0u)
	{
		// The native sample of a perspective rectangle has no linear way to its subsamples.
		fb_sample.mode = perspective ? FB_EFFECT_OFF : FB_EFFECT_RECTANGLE;
		ivec2 native_pos = ivec2(x, y) & ~(SCALING_FACTOR - 1);
		if ((setup_flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) == 0u)
		{
			int rect_xh = int(triangle_setup.elems[primitive_index].xh);
			int rect_yh = int(triangle_setup.elems[primitive_index].yh);
			native_pos = tex_rect_clamp_position(tex_rect_footprint(
					rect_xh, int(triangle_setup.elems[primitive_index].xl),
					rect_yh, int(triangle_setup.elems[primitive_index].yl), aa_enable,
					(setup_flags & TRIANGLE_SETUP_INTERLACE_FIELD_BIT) != 0u,
					(setup_flags & TRIANGLE_SETUP_INTERLACE_KEEP_ODD_BIT) != 0u), native_pos);
			native_dx = native_pos.x - span_setup.interpolation_base_x;
			if (native_pos.y != y)
				native_stzw = tex_rect_row_stzw(rect_xh, rect_yh, attr.stzw, attr.dstzw_dx, attr.dstzw_de, native_pos.y);
		}
		fb_sample.offset = fb_effect_rectangle_offset(
				clamp(unsnapped_pos - native_pos, ivec2(0), ivec2(SCALING_FACTOR - 1)),
				attr.dstzw_dx.xy, attr.dstzw_dy.xy);
	}
#endif
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	// The native sample coordinates of a replaced, unsnapped texture
	// rectangle above 1x, and whether its replaced taps are clamped to them.
	ivec4 hires_rect_st = ivec4(0);
	bool hires_rect_clamp = false;
#endif
	if (SCALING_FACTOR > 1 && (setup_flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) == 0u &&
	    (uint(state_indices.elems[primitive_index].other.x) & INSTANCE_TEX_RECT_BIT) != 0u)
	{
		bool edge_clamp = true;
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		// Replacement texels are addressed by their own rules (ADR-0010); the
		// clamp covers draws that sample native texels only.
		uint clamp_tile0 = uint(setup_tile) & 7u;
		uint clamp_tile1 = uses_pipelined_texel1 ? clamp_tile0 : ((clamp_tile0 + 1u) & 7u);
		if (uses_texel0 && tile_uses_hires_replacement(
				load_tile_info(uint(state_indices.elems[primitive_index].tile_infos[clamp_tile0]))))
			edge_clamp = false;
		if ((uses_texel1 || uses_pipelined_texel1) && tile_uses_hires_replacement(
				load_tile_info(uint(state_indices.elems[primitive_index].tile_infos[clamp_tile1]))))
			edge_clamp = false;
#endif
		if (edge_clamp)
		{
			int rect_xh = int(triangle_setup.elems[primitive_index].xh);
			int rect_yh = int(triangle_setup.elems[primitive_index].yh);
			TexRectFootprint footprint = tex_rect_footprint(
					rect_xh, int(triangle_setup.elems[primitive_index].xl),
					rect_yh, int(triangle_setup.elems[primitive_index].yl), aa_enable,
					(setup_flags & TRIANGLE_SETUP_INTERLACE_FIELD_BIT) != 0u,
					(setup_flags & TRIANGLE_SETUP_INTERLACE_KEEP_ODD_BIT) != 0u);
			ivec2 tex_pos = tex_rect_clamp_position(footprint, ivec2(x, y));
			// A texture rectangle's left edge is vertical, so every row shares the interpolation base.
			tex_dx = tex_pos.x - span_setup.interpolation_base_x;
			if (tex_pos.y != y)
				tex_stzw = tex_rect_row_stzw(rect_xh, rect_yh, attr.stzw, attr.dstzw_dx, attr.dstzw_de, tex_pos.y);
		}
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		else
		{
			// A replaced rectangle: its replacement taps are clamped to the
			// texels its native samples read (tex_rect_replaced_clamp.h).
			int rect_xh = int(triangle_setup.elems[primitive_index].xh);
			int rect_yh = int(triangle_setup.elems[primitive_index].yh);
			TexRectFootprint footprint = tex_rect_footprint(
					rect_xh, int(triangle_setup.elems[primitive_index].xl),
					rect_yh, int(triangle_setup.elems[primitive_index].yl), aa_enable,
					(setup_flags & TRIANGLE_SETUP_INTERLACE_FIELD_BIT) != 0u,
					(setup_flags & TRIANGLE_SETUP_INTERLACE_KEEP_ODD_BIT) != 0u);
			hires_rect_clamp = footprint.valid;
			if (hires_rect_clamp)
				hires_rect_st = tex_rect_native_st_bounds(footprint, rect_xh, rect_yh, attr.stzw, attr.dstzw_dx,
				                                          attr.dstzw_de, span_setup.interpolation_base_x, perspective);
		}
#endif
	}

	// A texture rectangle has no Z or W gradient (rdp_tex_rect_policy.hpp), so
	// the edge clamp leaves Z as it is.
	interpolate_stz(tex_stzw, attr.dstzw_dx, attr.dstzw_dy, tex_dx, coverage, perspective, st_derivatives,
	                tex_interpolation_direction, st, st_dx, st_dy, z, perspective_overflow);

	ivec2 st_ddx = ivec2(0), st_ddy = ivec2(0);
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	if (st_derivatives)
	{
		st_ddx = st_dx - st;
		st_ddy = st_dy - st;
		// NATIVE_LOD derivatives span one native pixel; normalize them to
		// one output pixel for replacement footprint purposes.
		if (SCALING_FACTOR > 1 && uses_lod && (setup_flags & TRIANGLE_SETUP_NATIVE_LOD_BIT) != 0)
		{
			st_ddx /= SCALING_FACTOR;
			st_ddy /= SCALING_FACTOR;
		}
	}
#endif

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	ivec4 hires_point_stzw = span_setup.stzw;
	int hires_point_dx = dx;
	bool hires_point_rectangle = !perspective && (setup_tile & TRIANGLE_SETUP_TILE_HIRES_TEX_RECT_BIT) != 0u;
	// Swapped-axis rectangles currently snap to native output pixels. Center
	// that native footprint, rather than a subpixel which is never traversed.
	int hires_center_scaling_log2 = hires_point_rectangle &&
		(setup_flags & TRIANGLE_SETUP_DISABLE_UPSCALING_BIT) != 0u ? 0 : SCALING_LOG2;
#endif

#if defined(FB_EFFECT) && FB_EFFECT
	fb_sample.st = st;
	if (fb_sample.mode == FB_EFFECT_RECTANGLE)
		fb_sample.st = interpolate_st_single(native_stzw, attr.dstzw_dx, native_dx, false);
#endif

	// Sample textures.
	uint tile0 = uint(setup_tile) & 7u;
	uint tile1 = (tile0 + 1) & 7u;
	// Bits 6 and 7 of the tile byte may carry hi-res marks (rdp_data_structures.hpp).
	uint max_level = (uint(setup_tile) >> 3u) & 7u;
	int min_lod = derived.min_lod;

	// Set for a draw that neither reads LOD_FRACTION nor has texture LOD on
	// (RASTERIZATION_USES_LOD_BIT), so that no driver reads an uninitialised value.
	// 1-cycle mode computes the fraction as 2-cycle mode does. That is not
	// hardware-verified: krom's 44 ROM pictures and Angrylion agree on it, while
	// n64brew (Set Combine Mode) calls LOD_FRACTION "not valid" there, marked
	// TOVERIFY. A console replay settles it.
	i16 lod_frac = i16(0);
	if (uses_lod)
	{
		compute_lod_2cycle(tile0, tile1, lod_frac, max_level, min_lod, st, st_dx, st_dy, perspective_overflow,
		                   tex_lod_en, sharpen_lod_en, detail_lod_en);
	}

	i16x4 texel0, texel1;
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	hires_raw_colour = (static_state_flags & RASTERIZATION_HIRES_CUTOUT_SURFACE_BIT) != 0;
#endif

	if (uses_texel0)
	{
		uint tile_info_index0 = uint(state_indices.elems[primitive_index].tile_infos[tile0]);
		TileInfo tile_info0 = load_tile_info(tile_info_index0);
#ifdef RASTERIZER_SPEC_CONSTANT
		if ((STATIC_STATE_FLAGS & RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT) != 0)
		{
			tile_info0.fmt = u8(TEX_FMT);
			tile_info0.size = u8(TEX_SIZE);
		}
#endif
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		ivec2 native_st0 = st;
		ivec2 hires_point_bias0 = ivec2(0);
		if (!sample_quad && tile_uses_hires_replacement(tile_info0))
		{
			st = interpolate_hires_point_center(hires_point_stzw, attr.dstzw_dx, attr.dstzw_dy,
			                                    hires_point_dx, perspective, hires_center_scaling_log2);
			if (hires_point_rectangle)
				hires_point_bias0 = hires_point_rectangle_bias(tile_info0, attr.stzw.xy >> 16,
				                                                attr.dstzw_dx.xy, attr.dstzw_dy.xy);
		}
		else if (sample_quad && hires_point_rectangle && tile_uses_hires_replacement(tile_info0))
		{
			st = interpolate_hires_filtered_rectangle(hires_point_stzw, attr.dstzw_dx, attr.dstzw_dy,
			                                          hires_point_dx, hires_center_scaling_log2);
		}
#endif
		texel0 = sample_texture(tile_info0, tmem_instance_index, st, st_ddx, st_ddy, tlut, tlut_type, sample_quad, mid_texel, false, bilerp0, derived.factors, i16x4(0)
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		                        , hires_point_bias0, tile_info_index0, hires_rect_st, hires_rect_clamp
#endif
#if defined(FB_EFFECT) && FB_EFFECT
		                        , fb_sample
#endif
		                        );
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		st = native_st0;
		// sample_texture leaves replacement texels unconverted; keep their
		// point-sampled filter-bypass conversion here.
		if (!sample_quad && !bilerp0 && tile_uses_hires_replacement(tile_info0))
			texel0 = texture_convert_factors(texel0, derived.factors);
#endif
	}

	// A very awkward mechanism where we peek into the next pixel, or in some cases, the next scanline's first pixel.
	if (uses_pipelined_texel1)
	{
		int next_line = SCALING_FACTOR * span_offsets.offset + (y - SCALING_FACTOR * span_offsets.ylo) + (1 << shade_grid_log2);
		bool valid_line = uint(span_setups.elems[next_line].valid_line) != 0u;
		bool long_span = span_setup.lodlength >= 8;
		bool end_span = (x >> shade_grid_log2) == ((flip ? span_setup.end_x : span_setup.start_x) >> shade_grid_log2);

		if (end_span && long_span && valid_line)
		{
			ivec3 stw = span_setups.elems[next_line].stzw.xyw >> 16;
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
			hires_point_stzw = span_setups.elems[next_line].stzw;
			hires_point_dx = 0;
#endif
			if (perspective)
			{
				bool st_overflow;
				st = perspective_divide(stw, st_overflow);
			}
			else
				st = no_perspective_divide(stw);
#if defined(FB_EFFECT) && FB_EFFECT
			// The next line's first sample has no subsamples of its own.
			fb_sample.mode = FB_EFFECT_OFF;
#endif
		}
		else
		{
#if defined(FB_EFFECT) && FB_EFFECT
			// One output pixel on is one native pixel on, at the same subsample.
			fb_sample.st = interpolate_st_single(
					native_stzw, attr.dstzw_dx, native_dx + interpolation_direction * SCALING_FACTOR, perspective);
#endif
			st = interpolate_st_single(tex_stzw, attr.dstzw_dx, tex_dx + interpolation_direction * SCALING_FACTOR, perspective);
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
			hires_point_dx = dx + interpolation_direction * SCALING_FACTOR;
#endif
		}

		tile1 = tile0;
		uses_texel1 = true;
	}

	if (uses_texel1)
	{
		if (convert_one && !bilerp1)
		{
			texel1 = texture_convert_factors(texel0, derived.factors);
		}
		else
		{
			uint tile_info_index1 = uint(state_indices.elems[primitive_index].tile_infos[tile1]);
			TileInfo tile_info1 = load_tile_info(tile_info_index1);
#ifdef RASTERIZER_SPEC_CONSTANT
			if ((STATIC_STATE_FLAGS & RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT) != 0)
			{
				tile_info1.fmt = u8(TEX_FMT);
				tile_info1.size = u8(TEX_SIZE);
			}
#endif
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
			ivec2 native_st1 = st;
			ivec2 hires_point_bias1 = ivec2(0);
			if (!sample_quad && tile_uses_hires_replacement(tile_info1))
			{
				st = interpolate_hires_point_center(hires_point_stzw, attr.dstzw_dx, attr.dstzw_dy,
				                                    hires_point_dx, perspective, hires_center_scaling_log2);
				if (hires_point_rectangle)
					hires_point_bias1 = hires_point_rectangle_bias(tile_info1, attr.stzw.xy >> 16,
					                                                attr.dstzw_dx.xy, attr.dstzw_dy.xy);
			}
			else if (sample_quad && hires_point_rectangle && tile_uses_hires_replacement(tile_info1))
			{
				st = interpolate_hires_filtered_rectangle(hires_point_stzw, attr.dstzw_dx, attr.dstzw_dy,
				                                          hires_point_dx, hires_center_scaling_log2);
			}
#endif
			texel1 = sample_texture(tile_info1, tmem_instance_index, st, st_ddx, st_ddy, tlut, tlut_type, sample_quad, mid_texel,
			                        convert_one, bilerp1, derived.factors, texel0
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
			                        // Pipelined TEXEL1 reads the next pixel, past the footprint on the console
			                        // too; it keeps its unclamped address.
			                        , hires_point_bias1, tile_info_index1, hires_rect_st,
			                        hires_rect_clamp && !uses_pipelined_texel1
#endif
#if defined(FB_EFFECT) && FB_EFFECT
			                        , fb_sample
#endif
			                        );
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
			st = native_st1;
			if (!sample_quad && !tlut && !bilerp1 && tile_uses_hires_replacement(tile_info1))
				texel1 = texture_convert_factors(texel1, derived.factors);
#endif
		}
	}

	// The second combiner cycle's TEXEL1: the next pixel's TEXEL0, one pixel
	// further along the span. Above 1x that is a native pixel on a texture
	// rectangle, whose texels are laid out for native pixels, and an output pixel
	// on a triangle: a native one would show distant textures twice.
	// Unlike 1-cycle mode, the last pixel of a span does not read the next
	// line's first pixel. With LOD on, the console takes the tile from the next
	// pixel's LOD; this takes this pixel's.
	i16x4 next_texel0 = texel0;
	if (uses_next_texel0)
	{
		int next_pixel = interpolation_direction;
		if ((uint(state_indices.elems[primitive_index].other.x) & INSTANCE_TEX_RECT_BIT) != 0u)
			next_pixel *= SCALING_FACTOR;
		st = interpolate_st_single(tex_stzw, attr.dstzw_dx, tex_dx + next_pixel, perspective);
#if defined(FB_EFFECT) && FB_EFFECT
		// The same step, at the same subsample.
		fb_sample.st = interpolate_st_single(native_stzw, attr.dstzw_dx, native_dx + next_pixel, perspective);
#endif
		uint next_tile_info_index = uint(state_indices.elems[primitive_index].tile_infos[tile0]);
		TileInfo next_tile_info = load_tile_info(next_tile_info_index);
#ifdef RASTERIZER_SPEC_CONSTANT
		if ((STATIC_STATE_FLAGS & RASTERIZATION_USE_STATIC_TEXTURE_SIZE_FORMAT_BIT) != 0)
		{
			next_tile_info.fmt = u8(TEX_FMT);
			next_tile_info.size = u8(TEX_SIZE);
		}
#endif
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		ivec2 next_hires_bias = ivec2(0);
		if (!sample_quad && tile_uses_hires_replacement(next_tile_info))
		{
			st = interpolate_hires_point_center(hires_point_stzw, attr.dstzw_dx, attr.dstzw_dy,
			                                    hires_point_dx + next_pixel, perspective,
			                                    hires_center_scaling_log2);
			if (hires_point_rectangle)
				next_hires_bias = hires_point_rectangle_bias(next_tile_info, attr.stzw.xy >> 16,
				                                             attr.dstzw_dx.xy, attr.dstzw_dy.xy);
		}
		else if (sample_quad && hires_point_rectangle && tile_uses_hires_replacement(next_tile_info))
		{
			st = interpolate_hires_filtered_rectangle(hires_point_stzw, attr.dstzw_dx, attr.dstzw_dy,
			                                          hires_point_dx + next_pixel, hires_center_scaling_log2);
		}
#endif
		next_texel0 = sample_texture(next_tile_info, tmem_instance_index, st, st_ddx, st_ddy, tlut, tlut_type, sample_quad,
		                             mid_texel, false, bilerp0, derived.factors, i16x4(0)
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		                             // Past the footprint on the console too: no clamp to it.
		                             , next_hires_bias, next_tile_info_index, hires_rect_st, false
#endif
#if defined(FB_EFFECT) && FB_EFFECT
		                             , fb_sample
#endif
		                             );
#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
		if (!sample_quad && !bilerp0 && tile_uses_hires_replacement(next_tile_info))
			next_texel0 = texture_convert_factors(next_texel0, derived.factors);
#endif
	}

	int rgb_dith, alpha_dith;
	dither_coefficients(x, y >> int(interlace_en), static_state_dither >> 2, static_state_dither & 3, rgb_dith, alpha_dith);

	// Run combiner.
	u8x4 combined;
	u8 alpha_reference;
	if (multi_cycle)
	{
		CombinerInputs combined_inputs =
				CombinerInputs(derived.constant_muladd0, derived.constant_mulsub0, derived.constant_mul0, derived.constant_add0,
				               shade, u8x4(0), texel0, texel1, lod_frac, noise_get_combiner());

		combined_inputs.combined = combiner_cycle0(combined_inputs,
		                                           combiner_inputs_rgb0,
		                                           combiner_inputs_alpha0,
		                                           alpha_dith, coverage_count, cvg_times_alpha, alpha_cvg_select,
		                                           alpha_test, alpha_reference);

		combined_inputs.constant_muladd = derived.constant_muladd1;
		combined_inputs.constant_mulsub = derived.constant_mulsub1;
		combined_inputs.constant_mul = derived.constant_mul1;
		combined_inputs.constant_add = derived.constant_add1;

		// Pipelining: in cycle1, texel1 is promoted to texel0, and texel1 is the
		// next pixel's texel0. Monster Truck Madness 64 draws its text that way.
		combined_inputs.texel0 = texel1;
		combined_inputs.texel1 = next_texel0;

		// Resample the noise at some arbitrary other offset.
		// This only matters if both noise combiner inputs take noise (very weird).
		if ((static_state_flags & RASTERIZATION_NEED_NOISE_DUAL_BIT) != 0)
		{
			reseed_noise(x + 1023, y + 7, primitive_index + global_constants.fb_info.base_primitive_index + 11);
			combined_inputs.noise = noise_get_combiner();
		}

		combined = u8x4(combiner_cycle1(combined_inputs,
		                                combiner_inputs_rgb1,
		                                combiner_inputs_alpha1,
		                                alpha_dith, coverage_count, cvg_times_alpha, alpha_cvg_select));
	}
	else
	{
		CombinerInputs combined_inputs =
				CombinerInputs(derived.constant_muladd1, derived.constant_mulsub1, derived.constant_mul1, derived.constant_add1,
				               shade, u8x4(0), texel0, texel1, lod_frac, noise_get_combiner());

		combined = u8x4(combiner_cycle1(combined_inputs,
		                                combiner_inputs_rgb1,
		                                combiner_inputs_alpha1,
		                                alpha_dith, coverage_count, cvg_times_alpha, alpha_cvg_select));

		alpha_reference = combined.a;
	}

#if defined(HIRES_REPLACEMENT) && HIRES_REPLACEMENT
	// HLE-alpha-kill (INSTANCE_HIRES_ALPHA_KILL_BIT): this draw samples
	// a replacement and either a texture reaches the alpha it consumes or its
	// final blend cycle is a src-alpha-over-memory mode (ADR-0018). HLE
	// renderers, which packs are authored against, blend such pixels away
	// when combined alpha is ~0; the faithful blender would
	// write them unblended (force_blend off ignores alpha on interior
	// pixels), materializing effect quads choreographed to be invisible
	// through shade alpha. The < 8 threshold absorbs alpha dither; an HLE
	// renderer leaves under 3% contribution for such pixels anyway.
	if ((states.w & INSTANCE_HIRES_ALPHA_KILL_BIT) != 0u &&
	    global_constants.fb_info.hires_replacement != 0u && combined.a < U8_C(8))
		return false;
#endif

	// After combiner, color can be modified to 0 through alpha-to-cvg, so check for potential write_enable here.
	// If we're not using AA, the first coverage bit is used instead, coverage count is ignored.
	if (aa_enable && coverage_count == 0)
		return false;

	if (alpha_test)
	{
		u8 alpha_threshold;
		if (alpha_test_dither)
			alpha_threshold = noise_get_blend_threshold();
		else
			alpha_threshold = derived.blend_color.a;

		if (alpha_reference < alpha_threshold)
			return false;
	}

	shaded.combined = combined;
	shaded.z_dith = (z << 9) | rgb_dith;
	shaded.coverage_count = u8(coverage_count);
	// Shade alpha needs to be passed separately since it might affect the blending stage.
	shaded.shade_alpha = u8(min(shade.a + alpha_dith, 0xff));
	return true;
}

#endif
