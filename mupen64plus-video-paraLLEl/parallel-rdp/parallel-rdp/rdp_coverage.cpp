// SPDX-License-Identifier: MIT

#include "rdp_coverage.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace RDP
{
namespace detail
{
const char *const coverage_feature_names[unsigned(CoverageFeature::Count)] = {
	"tex.sampled",
	"tex.lod",
	"tex.detail",
	"tex.sharpen",
	"tex.perspective",
	"tex.tlut_rgba16",
	"tex.tlut_ia16",
	"tex.bilinear",
	"tex.point",
	"tex.mid_texel",
	"tex.convert_texel0",
	"tex.convert_one",
	"combiner.cycle1_texel1_next_pixel",
	"combiner.cycle2_c1_texel0",
	"combiner.cycle2_c1_texel1",
	"combiner.cycle2_c2_texel0_is_texel1",
	"combiner.cycle2_c2_texel1_next_pixel",
	"combiner.cycle2_c2_shade_alpha_next_pixel",
	"combiner.lod_frac",
	"combiner.noise",
	"alpha.compare_threshold",
	"alpha.compare_dither",
	"alpha.compare_cycle2",
	"alpha.compare_copy",
	"cvg.cvg_times_alpha",
	"cvg.alpha_cvg_select",
	"cvg.cvg_times_alpha_and_select",
	"blend.antialias",
	"blend.force_blend",
	"blend.image_read",
	"blend.color_on_cvg",
	"blend.cycle2_c1_memory",
	"blend.fog",
	"cvg.dest_clamp",
	"cvg.dest_wrap",
	"cvg.dest_zap",
	"cvg.dest_save",
	"depth.test",
	"depth.update",
	"depth.prim_z",
	"depth.mode_opaque",
	"depth.mode_interpenetrating",
	"depth.mode_transparent",
	"depth.mode_decal",
	"dither.rgb_magic",
	"dither.rgb_bayer",
	"dither.rgb_noise",
	"dither.alpha_pattern",
	"dither.alpha_inv_pattern",
	"dither.alpha_noise",
	"raster.interlace",
	"fb.i4",
	"fb.i8",
	"fb.rgba16",
	"fb.ia16",
	"fb.rgba32",
};

const char *const coverage_shape_names[unsigned(CoverageShape::Count)] = {
	"triangle", "fill_rect", "tex_rect", "tex_rect_flip",
};

const char *const coverage_cycle_names[unsigned(CoverageCycle::Count)] = {
	"cycle1", "cycle2", "copy", "fill",
};

const char *const coverage_load_names[unsigned(CoverageLoad::Count)] = {
	"tile", "block", "tlut",
};

static const char *const hires_path_names[4] = {
	"triangle", "tex_rect", "tex_rect_flip", "copy_rect",
};

static const char *const texture_format_names[5] = { "rgba", "yuv", "ci", "ia", "i" };
static const char *const texture_size_names[4] = { "4", "8", "16", "32" };

CoverageCycle coverage_cycle(StaticRasterizationFlags flags)
{
	if (flags & RASTERIZATION_FILL_BIT)
		return CoverageCycle::Fill;
	if (flags & RASTERIZATION_COPY_BIT)
		return CoverageCycle::Copy;
	if (flags & RASTERIZATION_MULTI_CYCLE_BIT)
		return CoverageCycle::Cycle2;
	return CoverageCycle::Cycle1;
}

// A selector counts as read when it appears in any of the A, B, C or D slots,
// whatever the other slots hold; this is the renderer's own notion of use.
bool coverage_combiner_reads_texel0(const CombinerInputs &c)
{
	return c.rgb.muladd == RGBMulAdd::Texel0 || c.rgb.mulsub == RGBMulSub::Texel0 ||
	       c.rgb.mul == RGBMul::Texel0 || c.rgb.mul == RGBMul::Texel0Alpha ||
	       c.rgb.add == RGBAdd::Texel0 ||
	       c.alpha.muladd == AlphaAddSub::Texel0Alpha || c.alpha.mulsub == AlphaAddSub::Texel0Alpha ||
	       c.alpha.mul == AlphaMul::Texel0Alpha || c.alpha.add == AlphaAddSub::Texel0Alpha;
}

bool coverage_combiner_reads_texel1(const CombinerInputs &c)
{
	return c.rgb.muladd == RGBMulAdd::Texel1 || c.rgb.mulsub == RGBMulSub::Texel1 ||
	       c.rgb.mul == RGBMul::Texel1 || c.rgb.mul == RGBMul::Texel1Alpha ||
	       c.rgb.add == RGBAdd::Texel1 ||
	       c.alpha.muladd == AlphaAddSub::Texel1Alpha || c.alpha.mulsub == AlphaAddSub::Texel1Alpha ||
	       c.alpha.mul == AlphaMul::Texel1Alpha || c.alpha.add == AlphaAddSub::Texel1Alpha;
}

bool coverage_combiner_reads_shade_alpha(const CombinerInputs &c)
{
	return c.rgb.mul == RGBMul::ShadeAlpha ||
	       c.alpha.muladd == AlphaAddSub::ShadeAlpha || c.alpha.mulsub == AlphaAddSub::ShadeAlpha ||
	       c.alpha.mul == AlphaMul::ShadeAlpha || c.alpha.add == AlphaAddSub::ShadeAlpha;
}

bool coverage_combiner_reads_lod_frac(const CombinerInputs &c)
{
	return c.rgb.mul == RGBMul::LODFrac || c.alpha.mul == AlphaMul::LODFrac;
}

bool coverage_combiner_reads_noise(const CombinerInputs &c)
{
	return c.rgb.muladd == RGBMulAdd::Noise;
}

static bool blend_cycle_reads_memory(const BlendModes &b)
{
	return b.blend_1a == BlendMode1A::MemoryColor || b.blend_2a == BlendMode2A::MemoryColor ||
	       b.blend_2b == BlendMode2B::MemoryAlpha;
}

static bool blend_cycle_reads_fog(const BlendModes &b)
{
	return b.blend_1a == BlendMode1A::FogColor || b.blend_2a == BlendMode2A::FogColor ||
	       b.blend_1b == BlendMode1B::FogAlpha;
}

CoverageFeatureMask classify_coverage_primitive(const CoveragePrimitive &prim)
{
	CoverageFeatureMask mask = 0;
	const auto set = [&mask](CoverageFeature feature, bool enabled) {
		if (enabled)
			mask |= coverage_bit(feature);
	};
	const auto flags = prim.raster_flags;
	const auto has = [flags](uint32_t bit) { return (flags & bit) != 0; };

	set(CoverageFeature::Interlace, has(RASTERIZATION_INTERLACE_FIELD_BIT));
	set(CoverageFeature::FbFormat4, prim.fb_format == 0);
	set(CoverageFeature::FbFormat8, prim.fb_format == 1);
	set(CoverageFeature::FbFormat16, prim.fb_format == 2);
	set(CoverageFeature::FbFormatIa88, prim.fb_format == 3);
	set(CoverageFeature::FbFormat32, prim.fb_format == 4);

	const CoverageCycle cycle = coverage_cycle(flags);
	if (cycle == CoverageCycle::Fill)
		return mask;

	if (cycle == CoverageCycle::Copy)
	{
		set(CoverageFeature::TexTlutRgba16, has(RASTERIZATION_TLUT_BIT) && !has(RASTERIZATION_TLUT_TYPE_BIT));
		set(CoverageFeature::TexTlutIa16, has(RASTERIZATION_TLUT_BIT) && has(RASTERIZATION_TLUT_TYPE_BIT));
		set(CoverageFeature::AlphaCompareCopy, has(RASTERIZATION_ALPHA_TEST_BIT));
		return mask;
	}

	// 1-cycle mode runs the second combiner cycle's selectors (SetCombine's
	// *_1 fields) and the first blender cycle; 2-cycle runs both of each.
	const bool two_cycle = cycle == CoverageCycle::Cycle2;
	const CombinerInputs &first = prim.combiner[0];
	const CombinerInputs &second = prim.combiner[1];
	const bool second_t0 = coverage_combiner_reads_texel0(second);
	const bool second_t1 = coverage_combiner_reads_texel1(second);
	const bool first_t0 = two_cycle && coverage_combiner_reads_texel0(first);
	const bool first_t1 = two_cycle && coverage_combiner_reads_texel1(first);
	const bool textured = first_t0 || first_t1 || second_t0 || second_t1;

	set(CoverageFeature::Cycle1Texel1NextPixel, !two_cycle && second_t1);
	set(CoverageFeature::Cycle2Cycle1Texel0, first_t0);
	set(CoverageFeature::Cycle2Cycle1Texel1, first_t1);
	set(CoverageFeature::Cycle2Cycle2Texel0IsTexel1, two_cycle && second_t0);
	set(CoverageFeature::Cycle2Cycle2Texel1NextPixel, two_cycle && second_t1);
	set(CoverageFeature::Cycle2Cycle2ShadeAlphaNextPixel, two_cycle && coverage_combiner_reads_shade_alpha(second));
	set(CoverageFeature::CombinerLodFrac, coverage_combiner_reads_lod_frac(second) ||
	                                      (two_cycle && coverage_combiner_reads_lod_frac(first)));
	set(CoverageFeature::CombinerNoise, coverage_combiner_reads_noise(second) ||
	                                    (two_cycle && coverage_combiner_reads_noise(first)));

	if (textured)
	{
		const bool lod = has(RASTERIZATION_TEX_LOD_ENABLE_BIT);
		const bool bilinear = has(RASTERIZATION_SAMPLE_MODE_BIT);
		set(CoverageFeature::TexSampled, true);
		set(CoverageFeature::TexLod, lod);
		set(CoverageFeature::TexDetail, lod && has(RASTERIZATION_DETAIL_LOD_ENABLE_BIT));
		set(CoverageFeature::TexSharpen, lod && has(RASTERIZATION_SHARPEN_LOD_ENABLE_BIT));
		set(CoverageFeature::TexPerspective, has(RASTERIZATION_PERSPECTIVE_CORRECT_BIT));
		set(CoverageFeature::TexTlutRgba16, has(RASTERIZATION_TLUT_BIT) && !has(RASTERIZATION_TLUT_TYPE_BIT));
		set(CoverageFeature::TexTlutIa16, has(RASTERIZATION_TLUT_BIT) && has(RASTERIZATION_TLUT_TYPE_BIT));
		set(CoverageFeature::TexBilinear, bilinear);
		set(CoverageFeature::TexPoint, !bilinear);
		set(CoverageFeature::TexMidTexel, bilinear && has(RASTERIZATION_SAMPLE_MID_TEXEL_BIT));
		set(CoverageFeature::TexConvertTexel0, !has(RASTERIZATION_BILERP_0_BIT));
		set(CoverageFeature::TexConvertOne, two_cycle && has(RASTERIZATION_CONVERT_ONE_BIT));
	}

	const bool alpha_test = has(RASTERIZATION_ALPHA_TEST_BIT);
	set(CoverageFeature::AlphaCompareThreshold, alpha_test && !has(RASTERIZATION_ALPHA_TEST_DITHER_BIT));
	set(CoverageFeature::AlphaCompareDither, alpha_test && has(RASTERIZATION_ALPHA_TEST_DITHER_BIT));
	set(CoverageFeature::AlphaCompareCycle2, alpha_test && two_cycle);
	set(CoverageFeature::CvgTimesAlpha, has(RASTERIZATION_CVG_TIMES_ALPHA_BIT));
	set(CoverageFeature::AlphaCvgSelect, has(RASTERIZATION_ALPHA_CVG_SELECT_BIT));
	set(CoverageFeature::CvgTimesAlphaAndSelect,
	    has(RASTERIZATION_CVG_TIMES_ALPHA_BIT) && has(RASTERIZATION_ALPHA_CVG_SELECT_BIT));
	set(CoverageFeature::BlendAntialias, has(RASTERIZATION_AA_BIT));

	const unsigned rgb_dither = (prim.dither >> 2) & 3;
	const unsigned alpha_dither = prim.dither & 3;
	set(CoverageFeature::RgbDitherMagic, rgb_dither == unsigned(RGBDitherMode::Magic));
	set(CoverageFeature::RgbDitherBayer, rgb_dither == unsigned(RGBDitherMode::Bayer));
	set(CoverageFeature::RgbDitherNoise, rgb_dither == unsigned(RGBDitherMode::Noise));
	set(CoverageFeature::AlphaDitherPattern, alpha_dither == unsigned(AlphaDitherMode::Pattern));
	set(CoverageFeature::AlphaDitherInvPattern, alpha_dither == unsigned(AlphaDitherMode::InvPattern));
	set(CoverageFeature::AlphaDitherNoise, alpha_dither == unsigned(AlphaDitherMode::Noise));

	if (prim.depth_blend)
	{
		const auto &db = *prim.depth_blend;
		const auto db_has = [&db](uint32_t bit) { return (db.flags & bit) != 0; };
		set(CoverageFeature::BlendForce, db_has(DEPTH_BLEND_FORCE_BLEND_BIT));
		set(CoverageFeature::BlendImageRead, db_has(DEPTH_BLEND_IMAGE_READ_ENABLE_BIT));
		set(CoverageFeature::BlendColorOnCvg, db_has(DEPTH_BLEND_COLOR_ON_COVERAGE_BIT));
		set(CoverageFeature::BlendCycle2Cycle1Memory, two_cycle && blend_cycle_reads_memory(db.blend_cycles[0]));
		set(CoverageFeature::BlendFog, blend_cycle_reads_fog(db.blend_cycles[0]) ||
		                               (two_cycle && blend_cycle_reads_fog(db.blend_cycles[1])));
		set(CoverageFeature::CvgDestClamp, db.coverage_mode == CoverageMode::Clamp);
		set(CoverageFeature::CvgDestWrap, db.coverage_mode == CoverageMode::Wrap);
		set(CoverageFeature::CvgDestZap, db.coverage_mode == CoverageMode::Zap);
		set(CoverageFeature::CvgDestSave, db.coverage_mode == CoverageMode::Save);
		const bool depth_test = db_has(DEPTH_BLEND_DEPTH_TEST_BIT);
		const bool depth_update = db_has(DEPTH_BLEND_DEPTH_UPDATE_BIT);
		set(CoverageFeature::DepthTest, depth_test);
		set(CoverageFeature::DepthUpdate, depth_update);
		set(CoverageFeature::DepthPrimZ, prim.prim_depth && (depth_test || depth_update));
		set(CoverageFeature::ZModeOpaque, depth_test && db.z_mode == ZMode::Opaque);
		set(CoverageFeature::ZModeInterpenetrating, depth_test && db.z_mode == ZMode::Interpenetrating);
		set(CoverageFeature::ZModeTransparent, depth_test && db.z_mode == ZMode::Transparent);
		set(CoverageFeature::ZModeDecal, depth_test && db.z_mode == ZMode::Decal);
	}

	return mask;
}

CoverageByteRange coverage_load_byte_range(const CoverageLoadInfo &load)
{
	const uint64_t bits = uint64_t(4) << unsigned(load.size);
	uint64_t first = 0, count = 0;

	if (load.kind == CoverageLoad::Block)
	{
		// LoadBlock: shi - slo + 1 texels from texel slo of row tlo.
		count = ((load.shi - load.slo) + 1) & 0xfff;
		if (count == 0 || count > 2048)
			return {};
		first = uint64_t(load.slo) + uint64_t(load.tex_width) * load.tlo;
	}
	else
	{
		// LoadTile and LoadTLUT: rows tlo..thi of columns slo..shi (10.2 fixed
		// point), bounded from the first texel of the first row to the last
		// texel of the last row, including the row gaps between them.
		const unsigned t0 = load.tlo >> 2, t1 = load.thi >> 2;
		if (t1 < t0)
			return {};
		const unsigned per_line = (((load.shi >> 2) - (load.slo >> 2)) + 1) & 0xfff;
		if (per_line == 0)
			return {};
		first = uint64_t(t0) * load.tex_width + (load.slo >> 2);
		count = uint64_t(t1 - t0) * load.tex_width + per_line;
	}

	const uint64_t begin = load.tex_addr + (first * bits) / 8;
	const uint64_t end = load.tex_addr + ((first + count) * bits + 7) / 8;
	CoverageByteRange range;
	range.begin = uint32_t(std::min<uint64_t>(begin, UINT32_MAX));
	range.end = uint32_t(std::min<uint64_t>(end, UINT32_MAX));
	return range;
}

uint32_t coverage_fb_bytes_per_pixel_log2(uint32_t fb_format)
{
	switch (fb_format)
	{
	case 2: // RGBA5551
	case 3: // IA88
		return 1;
	case 4: // RGBA8888
		return 2;
	default: // I4 is stored as 8-bit, I8
		return 0;
	}
}
}

static uint64_t fnv1a(uint64_t hash, const void *data, size_t size)
{
	const auto *bytes = static_cast<const uint8_t *>(data);
	for (size_t i = 0; i < size; i++)
	{
		hash ^= bytes[i];
		hash *= 0x100000001b3ull;
	}
	return hash;
}

template <typename T>
static uint64_t fnv1a_value(uint64_t hash, const T &value)
{
	return fnv1a(hash, &value, sizeof(value));
}

static constexpr uint64_t FnvBasis = 0xcbf29ce484222325ull;

// Raster flags set by SetOtherModes and SetScissor; the rest are derived per draw.
static constexpr StaticRasterizationFlags OtherModesRasterFlags =
		RASTERIZATION_INTERLACE_FIELD_BIT | RASTERIZATION_INTERLACE_KEEP_ODD_BIT | RASTERIZATION_AA_BIT |
		RASTERIZATION_PERSPECTIVE_CORRECT_BIT | RASTERIZATION_TLUT_BIT | RASTERIZATION_TLUT_TYPE_BIT |
		RASTERIZATION_CVG_TIMES_ALPHA_BIT | RASTERIZATION_ALPHA_CVG_SELECT_BIT | RASTERIZATION_MULTI_CYCLE_BIT |
		RASTERIZATION_TEX_LOD_ENABLE_BIT | RASTERIZATION_SHARPEN_LOD_ENABLE_BIT |
		RASTERIZATION_DETAIL_LOD_ENABLE_BIT | RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT |
		RASTERIZATION_SAMPLE_MODE_BIT | RASTERIZATION_ALPHA_TEST_BIT | RASTERIZATION_ALPHA_TEST_DITHER_BIT |
		RASTERIZATION_SAMPLE_MID_TEXEL_BIT | RASTERIZATION_CONVERT_ONE_BIT | RASTERIZATION_BILERP_0_BIT |
		RASTERIZATION_BILERP_1_BIT;

RdpCoverage *RdpCoverage::from_environment()
{
	static const std::unique_ptr<RdpCoverage> instance = []() -> std::unique_ptr<RdpCoverage> {
		const char *path = getenv("PARALLEL_RDP_COVERAGE");
		if (!path || !*path)
			return nullptr;
		uint32_t interval = 0;
		if (const char *env = getenv("PARALLEL_RDP_COVERAGE_INTERVAL_FRAMES"))
		{
			const long long value = strtoll(env, nullptr, 0);
			interval = value > 0 ? uint32_t(std::min<long long>(value, UINT32_MAX)) : 0;
		}
		return std::unique_ptr<RdpCoverage>(new RdpCoverage(path, interval));
	}();
	return instance.get();
}

RdpCoverage::RdpCoverage(std::string path, uint32_t interval_frames)
	: output_path(std::move(path)), interval(interval_frames)
{
}

void RdpCoverage::record_primitive(const CoveragePrimitive &prim)
{
	primitive_count++;
	const CoverageCycle cycle = detail::coverage_cycle(prim.raster_flags);
	shape_cycle[unsigned(prim.shape)][unsigned(cycle)]++;

	const CoverageFeatureMask mask = detail::classify_coverage_primitive(prim);
	for (CoverageFeatureMask bits = mask; bits; bits &= bits - 1)
		features[__builtin_ctzll(bits)]++;

	const bool samples_texture = (mask & coverage_bit(CoverageFeature::TexSampled)) != 0 ||
	                             (cycle == CoverageCycle::Copy && prim.shape != CoverageShape::FillRectangle);
	if (samples_texture && prim.tile)
	{
		const unsigned fmt = unsigned(prim.tile->fmt), size = unsigned(prim.tile->size) & 3;
		if (fmt < 5)
			tex_formats[fmt][size]++;
		else
			tex_format_invalid++;

		uint64_t tile_hash = FnvBasis;
		tile_hash = fnv1a_value(tile_hash, prim.tile->offset);
		tile_hash = fnv1a_value(tile_hash, prim.tile->stride);
		tile_hash = fnv1a_value(tile_hash, prim.tile->fmt);
		tile_hash = fnv1a_value(tile_hash, prim.tile->size);
		tile_hash = fnv1a_value(tile_hash, prim.tile->palette);
		tile_hash = fnv1a_value(tile_hash, prim.tile->mask_s);
		tile_hash = fnv1a_value(tile_hash, prim.tile->shift_s);
		tile_hash = fnv1a_value(tile_hash, prim.tile->mask_t);
		tile_hash = fnv1a_value(tile_hash, prim.tile->shift_t);
		tile_hash = fnv1a_value(tile_hash, prim.tile->flags);
		distinct_texture_tiles.insert(tile_hash);
	}

	if (prim.combiner)
	{
		const uint64_t combiner_hash = fnv1a(FnvBasis, prim.combiner, 2 * sizeof(CombinerInputs));
		distinct_combiners.insert(combiner_hash);
		uint64_t modes_hash = fnv1a_value(combiner_hash, prim.raster_flags & OtherModesRasterFlags);
		modes_hash = fnv1a_value(modes_hash, prim.dither);
		if (prim.depth_blend)
		{
			const auto &db = *prim.depth_blend;
			modes_hash = fnv1a(modes_hash, db.blend_cycles, sizeof(db.blend_cycles));
			modes_hash = fnv1a_value(modes_hash, db.flags);
			modes_hash = fnv1a_value(modes_hash, db.coverage_mode);
			modes_hash = fnv1a_value(modes_hash, db.z_mode);
		}
		distinct_other_modes.insert(modes_hash);
	}

	if (prim.replacements_attached && samples_texture)
	{
		unsigned path = 0;
		if (prim.shape == CoverageShape::TextureRectangle || prim.shape == CoverageShape::TextureRectangleFlip)
		{
			if (cycle == CoverageCycle::Copy)
				path = 3;
			else
				path = prim.shape == CoverageShape::TextureRectangle ? 1 : 2;
		}
		hires.lookups[path]++;
		if (prim.samples_replacement)
			hires.hits[path]++;
		if (prim.hires_alpha_kill)
			hires.alpha_kill++;
	}

	track_images(prim);
}

void RdpCoverage::track_images(const CoveragePrimitive &prim)
{
	const uint64_t lines = prim.bottom_line >= 0 ? uint64_t(prim.bottom_line) + 1 : 0;

	const auto retire = [this](std::array<CoverageImage, MaxRecentImages> &ring, unsigned &next,
	                           const CoverageImage &image) {
		if (image.bytes == 0)
			return;
		for (auto &entry : ring)
		{
			if (entry.bytes != 0 && entry.addr == image.addr)
			{
				entry.bytes = std::max(entry.bytes, image.bytes);
				entry.frame = frame_count;
				return;
			}
		}
		ring[next] = image;
		ring[next].frame = frame_count;
		next = (next + 1) % MaxRecentImages;
	};

	const auto extend = [](CoverageImage &image, uint64_t bytes) {
		image.bytes = uint32_t(std::min<uint64_t>(std::max<uint64_t>(image.bytes, bytes), UINT32_MAX));
	};

	if (prim.color_addr != current_color.addr || prim.color_width != current_color_width ||
	    prim.fb_format != current_color_format)
	{
		retire(recent_color, recent_color_next, current_color);
		current_color = {};
		current_color.addr = prim.color_addr;
		current_color_width = prim.color_width;
		current_color_format = prim.fb_format;
	}
	current_color.frame = frame_count;
	extend(current_color, (uint64_t(prim.color_width) * lines) << detail::coverage_fb_bytes_per_pixel_log2(prim.fb_format));

	const bool uses_depth = prim.depth_blend &&
	                        (prim.depth_blend->flags & (DEPTH_BLEND_DEPTH_TEST_BIT | DEPTH_BLEND_DEPTH_UPDATE_BIT)) != 0 &&
	                        (prim.raster_flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT)) == 0;
	if (!uses_depth)
		return;
	if (prim.depth_addr != current_depth.addr || prim.color_width != current_depth_width)
	{
		retire(recent_depth, recent_depth_next, current_depth);
		current_depth = {};
		current_depth.addr = prim.depth_addr;
		current_depth_width = prim.color_width;
	}
	current_depth.frame = frame_count;
	extend(current_depth, uint64_t(prim.color_width) * lines * 2);
}

bool RdpCoverage::overlaps_recent(const std::array<CoverageImage, MaxRecentImages> &images,
                                  detail::CoverageByteRange range, uint32_t current_addr) const
{
	for (const auto &image : images)
	{
		if (image.bytes == 0 || image.addr == current_addr || frame_count - image.frame > RecentFrames)
			continue;
		if (detail::coverage_ranges_overlap(range, image))
			return true;
	}
	return false;
}

void RdpCoverage::record_load(const CoverageLoadInfo &load)
{
	loads[unsigned(load.kind)]++;
	if (load.renderer_coherency_flush)
		fb_reads.renderer_coherency_flush++;

	const auto range = detail::coverage_load_byte_range(load);
	const bool color_current = detail::coverage_ranges_overlap(range, current_color);
	const bool color_recent = overlaps_recent(recent_color, range, current_color.addr);
	const bool depth_current = detail::coverage_ranges_overlap(range, current_depth);
	const bool depth_recent = overlaps_recent(recent_depth, range, current_depth.addr);

	fb_reads.color_current += color_current;
	fb_reads.color_recent += color_recent;
	fb_reads.depth_current += depth_current;
	fb_reads.depth_recent += depth_recent;
	if (color_current || color_recent || depth_current || depth_recent)
	{
		fb_reads.any++;
		fb_reads.by_load[unsigned(load.kind)]++;
	}
}

bool RdpCoverage::record_frame()
{
	frame_count++;
	return interval != 0 && frame_count % interval == 0;
}

namespace
{
struct JsonCounts
{
	std::string text;
	bool first = true;

	void add(const std::string &name, uint64_t value)
	{
		text += first ? "\n    \"" : ",\n    \"";
		first = false;
		text += name;
		text += "\": ";
		text += std::to_string(value);
	}
};

std::string core_git_version()
{
#ifdef GIT_VERSION
	std::string version = GIT_VERSION;
	const auto start = version.find_first_not_of(' ');
	return start == std::string::npos ? std::string() : version.substr(start);
#else
	return {};
#endif
}
}

std::string RdpCoverage::to_json(const CoverageHiresTotals &hires_totals, unsigned upscaling, bool final) const
{
	using namespace detail;
	JsonCounts counts;
	counts.add("prim.total", primitive_count);
	for (unsigned s = 0; s < unsigned(CoverageShape::Count); s++)
	{
		uint64_t total = 0;
		for (unsigned c = 0; c < unsigned(CoverageCycle::Count); c++)
			total += shape_cycle[s][c];
		counts.add(std::string("shape.") + coverage_shape_names[s], total);
	}
	for (unsigned c = 0; c < unsigned(CoverageCycle::Count); c++)
	{
		uint64_t total = 0;
		for (unsigned s = 0; s < unsigned(CoverageShape::Count); s++)
			total += shape_cycle[s][c];
		counts.add(std::string("cycle.") + coverage_cycle_names[c], total);
	}
	for (unsigned s = 0; s < unsigned(CoverageShape::Count); s++)
		for (unsigned c = 0; c < unsigned(CoverageCycle::Count); c++)
			counts.add(std::string("prim.") + coverage_shape_names[s] + "." + coverage_cycle_names[c], shape_cycle[s][c]);
	for (unsigned f = 0; f < unsigned(CoverageFeature::Count); f++)
		counts.add(coverage_feature_names[f], features[f]);
	for (unsigned fmt = 0; fmt < 5; fmt++)
		for (unsigned size = 0; size < 4; size++)
			counts.add(std::string("texfmt.") + texture_format_names[fmt] + texture_size_names[size], tex_formats[fmt][size]);
	counts.add("texfmt.invalid", tex_format_invalid);
	for (unsigned l = 0; l < unsigned(CoverageLoad::Count); l++)
		counts.add(std::string("load.") + coverage_load_names[l], loads[l]);
	counts.add("fbread.color_current", fb_reads.color_current);
	counts.add("fbread.color_recent", fb_reads.color_recent);
	counts.add("fbread.depth_current", fb_reads.depth_current);
	counts.add("fbread.depth_recent", fb_reads.depth_recent);
	counts.add("fbread.any", fb_reads.any);
	for (unsigned l = 0; l < unsigned(CoverageLoad::Count); l++)
		counts.add(std::string("fbread.") + coverage_load_names[l], fb_reads.by_load[l]);
	counts.add("fbread.renderer_coherency_flush", fb_reads.renderer_coherency_flush);
	counts.add("distinct.other_modes", distinct_other_modes.size());
	counts.add("distinct.combiners", distinct_combiners.size());
	counts.add("distinct.texture_tiles", distinct_texture_tiles.size());
	for (unsigned p = 0; p < 4; p++)
		counts.add(std::string("hires.lookups.") + hires_path_names[p], hires.lookups[p]);
	for (unsigned p = 0; p < 4; p++)
		counts.add(std::string("hires.hits.") + hires_path_names[p], hires.hits[p]);
	counts.add("hires.alpha_kill_draws", hires.alpha_kill);
	counts.add("hires.load_lookups", hires_totals.load_lookups);
	counts.add("hires.load_hits", hires_totals.load_hits);
	counts.add("hires.load_misses", hires_totals.load_misses);
	counts.add("hires.draw_compat_hits", hires_totals.draw_compat_hits);
	counts.add("hires.draw_compat_ci_hits", hires_totals.draw_compat_ci_hits);
	counts.add("hires.draw_strong_hits", hires_totals.draw_strong_hits);
	counts.add("hires.draw_jabo_hits", hires_totals.draw_jabo_hits);
	counts.add("hires.draw_jabo_misses", hires_totals.draw_jabo_misses);
	counts.add("hires.texrect_snap_lifts", hires_totals.texrect_snap_lifts);
	counts.add("hires.cutout_surface_draws", hires_totals.cutout_surface_draws);

	std::string json = "{\n  \"schema\": \"parallelish-rdp-coverage\",\n  \"version\": 1,\n";
	json += "  \"final\": ";
	json += final ? "true" : "false";
	json += ",\n  \"core\": {\"renderer\": \"paraLLEl-RDP\", \"git_version\": \"" + core_git_version() + "\"},\n";
	json += "  \"upscaling\": " + std::to_string(upscaling) + ",\n";
	json += "  \"hires_attached\": ";
	json += hires_totals.attached ? "true" : "false";
	json += ",\n  \"frames\": " + std::to_string(frame_count) + ",\n";
	json += "  \"counts\": {" + counts.text + "\n  }\n}\n";
	return json;
}

bool RdpCoverage::write(const CoverageHiresTotals &hires_totals, unsigned upscaling, bool final) const
{
	const std::string json = to_json(hires_totals, upscaling, final);
	const std::string tmp = output_path + ".tmp";
	FILE *file = fopen(tmp.c_str(), "wb");
	if (!file)
		return false;
	const bool written = fwrite(json.data(), 1, json.size(), file) == json.size();
	const bool closed = fclose(file) == 0;
	if (!written || !closed || rename(tmp.c_str(), output_path.c_str()) != 0)
	{
		remove(tmp.c_str());
		return false;
	}
	return true;
}
}
