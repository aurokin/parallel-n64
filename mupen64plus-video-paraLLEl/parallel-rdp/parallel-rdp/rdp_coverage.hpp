// SPDX-License-Identifier: MIT

#pragma once

// RDP feature coverage counters (PARALLEL_RDP_COVERAGE=<path>).
//
// Counts, per emulation session, how many primitives the renderer was asked to
// draw with each RDP feature enabled, how many texture loads read from a
// recently rendered color or depth image, and how hi-res replacement served
// each draw path. Everything is decided on the CPU from the command stream and
// the renderer's decoded state at the moment a primitive is queued: a counter
// means "primitives whose state enables X", never "pixels where X happened".
// docs/RDP_COVERAGE.md defines every counter.
//
// The renderer holds an RdpCoverage pointer that is null unless the variable
// is set; each hook is one branch on that pointer. Nothing here feeds back
// into rendering or emulated state.

#include "rdp_common.hpp"
#include "rdp_data_structures.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>

// Coverage hooks run only when coverage is on; keep them out of line and out
// of the hot path's layout.
#if defined(__GNUC__) || defined(__clang__)
#define RDP_COVERAGE_HOOK __attribute__((noinline, cold))
#else
#define RDP_COVERAGE_HOOK
#endif

namespace RDP
{
// The RDP command that produced a primitive.
enum class CoverageShape : uint8_t
{
	Triangle = 0,
	FillRectangle,
	TextureRectangle,
	TextureRectangleFlip,
	Count
};

enum class CoverageCycle : uint8_t
{
	Cycle1 = 0,
	Cycle2,
	Copy,
	Fill,
	Count
};

// One bit per primitive-level feature. The order is the JSON order; names are
// in coverage_feature_names. Append new features before Count.
enum class CoverageFeature : uint8_t
{
	TexSampled = 0,
	TexLod,
	TexDetail,
	TexSharpen,
	TexPerspective,
	TexTlutRgba16,
	TexTlutIa16,
	TexBilinear,
	TexPoint,
	TexMidTexel,
	TexConvertTexel0,
	TexConvertOne,
	Cycle1Texel1NextPixel,
	Cycle2Cycle1Texel0,
	Cycle2Cycle1Texel1,
	Cycle2Cycle2Texel0IsTexel1,
	Cycle2Cycle2Texel1NextPixel,
	Cycle2Cycle2ShadeAlphaNextPixel,
	CombinerLodFrac,
	CombinerNoise,
	AlphaCompareThreshold,
	AlphaCompareDither,
	AlphaCompareCycle2,
	AlphaCompareCopy,
	CvgTimesAlpha,
	AlphaCvgSelect,
	CvgTimesAlphaAndSelect,
	BlendAntialias,
	BlendForce,
	BlendImageRead,
	BlendColorOnCvg,
	BlendCycle2Cycle1Memory,
	BlendFog,
	CvgDestClamp,
	CvgDestWrap,
	CvgDestZap,
	CvgDestSave,
	DepthTest,
	DepthUpdate,
	DepthPrimZ,
	ZModeOpaque,
	ZModeInterpenetrating,
	ZModeTransparent,
	ZModeDecal,
	RgbDitherMagic,
	RgbDitherBayer,
	RgbDitherNoise,
	AlphaDitherPattern,
	AlphaDitherInvPattern,
	AlphaDitherNoise,
	Interlace,
	FbFormat4,
	FbFormat8,
	FbFormat16,
	FbFormatIa88,
	FbFormat32,
	Count
};
static_assert(unsigned(CoverageFeature::Count) <= 64, "Coverage features must fit one 64-bit mask.");
using CoverageFeatureMask = uint64_t;

constexpr CoverageFeatureMask coverage_bit(CoverageFeature feature)
{
	return CoverageFeatureMask(1) << unsigned(feature);
}

// Texture loads by command.
enum class CoverageLoad : uint8_t
{
	Tile = 0,
	Block,
	Tlut,
	Count
};

// A rectangle of RDRAM a color or depth image covers. `bytes` is the extent
// drawn so far: width * (lowest drawn line + 1) * bytes per pixel.
struct CoverageImage
{
	uint32_t addr = 0;
	uint32_t bytes = 0;
	uint64_t frame = 0;
};

// The renderer state a primitive is queued with, as the hook sees it.
struct CoveragePrimitive
{
	CoverageShape shape = CoverageShape::Triangle;
	StaticRasterizationFlags raster_flags = 0;
	const CombinerInputs *combiner = nullptr; // [2]: first and second cycle
	uint32_t dither = 0;                      // SetOtherModes rgb/alpha dither selects
	const DepthBlendState *depth_blend = nullptr;
	bool prim_depth = false;
	const TileMeta *tile = nullptr; // the primitive's base tile
	uint32_t color_addr = 0;
	uint32_t color_width = 0;
	uint32_t fb_format = 0; // FBFormat
	uint32_t depth_addr = 0;
	int32_t bottom_line = -1; // last scanline the primitive can touch, scissor applied
	// Hi-res replacement, only meaningful when replacements_attached.
	bool replacements_attached = false;
	bool samples_replacement = false;
	bool hires_alpha_kill = false;
};

struct CoverageLoadInfo
{
	CoverageLoad kind = CoverageLoad::Tile;
	uint32_t tex_addr = 0;
	uint32_t tex_width = 0;
	TextureSize size = TextureSize::Bpp16;
	uint16_t slo = 0, tlo = 0, shi = 0, thi = 0;
	// The renderer's own pending-write check (tmem_upload_needs_flush) fired.
	bool renderer_coherency_flush = false;
};

// Counters the hi-res component already keeps, read when the file is written.
struct CoverageHiresTotals
{
	bool attached = false;
	uint64_t load_lookups = 0;
	uint64_t load_hits = 0;
	uint64_t load_misses = 0;
	uint64_t draw_compat_hits = 0;
	uint64_t draw_compat_ci_hits = 0;
	uint64_t draw_strong_hits = 0;
	uint64_t draw_jabo_hits = 0;
	uint64_t draw_jabo_misses = 0;
	uint64_t texrect_snap_lifts = 0;
	uint64_t cutout_surface_draws = 0;
};

namespace detail
{
extern const char *const coverage_feature_names[unsigned(CoverageFeature::Count)];
extern const char *const coverage_shape_names[unsigned(CoverageShape::Count)];
extern const char *const coverage_cycle_names[unsigned(CoverageCycle::Count)];
extern const char *const coverage_load_names[unsigned(CoverageLoad::Count)];

CoverageCycle coverage_cycle(StaticRasterizationFlags flags);

// Which texel a combiner selector set reads, per cycle. `cycle` is 0 for the
// first combiner cycle (SetCombine's *_0 fields), 1 for the second.
bool coverage_combiner_reads_texel0(const CombinerInputs &inputs);
bool coverage_combiner_reads_texel1(const CombinerInputs &inputs);
bool coverage_combiner_reads_shade_alpha(const CombinerInputs &inputs);
bool coverage_combiner_reads_lod_frac(const CombinerInputs &inputs);
bool coverage_combiner_reads_noise(const CombinerInputs &inputs);

// The feature mask of one primitive. Pure; see docs/RDP_COVERAGE.md.
CoverageFeatureMask classify_coverage_primitive(const CoveragePrimitive &prim);

// Half-open RDRAM byte range [begin, end) a load reads: the bounding range of
// its rows (Tile, TLUT) or its span (Block). Empty (begin == end) for a load
// the renderer drops as a no-op.
struct CoverageByteRange
{
	uint32_t begin = 0;
	uint32_t end = 0;
};
CoverageByteRange coverage_load_byte_range(const CoverageLoadInfo &load);

inline bool coverage_ranges_overlap(CoverageByteRange range, const CoverageImage &image)
{
	if (range.begin >= range.end || image.bytes == 0)
		return false;
	const uint64_t image_end = uint64_t(image.addr) + image.bytes;
	return range.begin < image_end && image.addr < range.end;
}

uint32_t coverage_fb_bytes_per_pixel_log2(uint32_t fb_format);
}

class RdpCoverage
{
public:
	// The instance for this process when PARALLEL_RDP_COVERAGE names a file,
	// else nullptr. Counts accumulate across renderer instances in a process.
	static RdpCoverage *from_environment();

	explicit RdpCoverage(std::string path, uint32_t interval_frames = 0);

	void record_primitive(const CoveragePrimitive &prim);
	void record_load(const CoverageLoadInfo &load);
	// One presented frame. Returns true when a periodic write is due.
	bool record_frame();

	// The JSON document. `final` is false for periodic snapshots.
	std::string to_json(const CoverageHiresTotals &hires, unsigned upscaling, bool final) const;
	// Writes to_json() to the path through a temporary file and a rename, so
	// a reader never sees a partial document.
	bool write(const CoverageHiresTotals &hires, unsigned upscaling, bool final) const;

	const std::string &path() const { return output_path; }
	uint64_t frames() const { return frame_count; }
	uint64_t primitives() const { return primitive_count; }
	uint64_t feature_count(CoverageFeature feature) const { return features[unsigned(feature)]; }
	uint64_t shape_cycle_count(CoverageShape shape, CoverageCycle cycle) const
	{
		return shape_cycle[unsigned(shape)][unsigned(cycle)];
	}
	uint64_t load_count(CoverageLoad kind) const { return loads[unsigned(kind)]; }

	struct FramebufferReads
	{
		uint64_t color_current = 0;
		uint64_t color_recent = 0;
		uint64_t depth_current = 0;
		uint64_t depth_recent = 0;
		uint64_t any = 0;
		uint64_t by_load[unsigned(CoverageLoad::Count)] = {};
		uint64_t renderer_coherency_flush = 0;
	};
	const FramebufferReads &framebuffer_reads() const { return fb_reads; }

	struct HiresPaths
	{
		// Paths: triangle, tex_rect, tex_rect_flip, copy_rect.
		uint64_t lookups[4] = {};
		uint64_t hits[4] = {};
		uint64_t alpha_kill = 0;
	};
	const HiresPaths &hires_paths() const { return hires; }

	// Recently rendered images kept for the framebuffer-read heuristic.
	static constexpr unsigned MaxRecentImages = 16;
	// A retired image stays recent for this many presented frames.
	static constexpr uint64_t RecentFrames = 2;

private:
	std::string output_path;
	uint32_t interval = 0;
	uint64_t frame_count = 0;
	uint64_t primitive_count = 0;
	uint64_t features[unsigned(CoverageFeature::Count)] = {};
	uint64_t shape_cycle[unsigned(CoverageShape::Count)][unsigned(CoverageCycle::Count)] = {};
	uint64_t loads[unsigned(CoverageLoad::Count)] = {};
	uint64_t tex_formats[5][4] = {};
	uint64_t tex_format_invalid = 0;
	FramebufferReads fb_reads;
	HiresPaths hires;

	std::unordered_set<uint64_t> distinct_other_modes;
	std::unordered_set<uint64_t> distinct_combiners;
	std::unordered_set<uint64_t> distinct_texture_tiles;

	CoverageImage current_color;
	uint32_t current_color_width = 0;
	uint32_t current_color_format = 0;
	CoverageImage current_depth;
	uint32_t current_depth_width = 0;
	std::array<CoverageImage, MaxRecentImages> recent_color = {};
	std::array<CoverageImage, MaxRecentImages> recent_depth = {};
	unsigned recent_color_next = 0;
	unsigned recent_depth_next = 0;

	void track_images(const CoveragePrimitive &prim);
	bool overlaps_recent(const std::array<CoverageImage, MaxRecentImages> &images,
	                     detail::CoverageByteRange range, uint32_t current_addr) const;
};
}
