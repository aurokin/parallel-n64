#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_coverage.hpp"
#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_other_modes_policy.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>

using namespace RDP;

namespace
{
void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << std::endl;
		std::exit(1);
	}
}

// A combiner that reads nothing but constants.
CombinerInputs constant_combiner()
{
	CombinerInputs c = {};
	c.rgb.muladd = RGBMulAdd::Zero;
	c.rgb.mulsub = RGBMulSub::Zero;
	c.rgb.mul = RGBMul::Zero;
	c.rgb.add = RGBAdd::Primitive;
	c.alpha.muladd = AlphaAddSub::Zero;
	c.alpha.mulsub = AlphaAddSub::Zero;
	c.alpha.mul = AlphaMul::Zero;
	c.alpha.add = AlphaAddSub::PrimitiveAlpha;
	return c;
}

// The raster and depth-blend state SetOtherModes decodes from its two words,
// through the renderer's own decoder.
struct Modes
{
	StaticRasterizationState raster = {};
	DepthBlendState depth_blend = {};
	CombinerInputs combiner[2] = { constant_combiner(), constant_combiner() };
	TileMeta tile = {};

	Modes(CycleType cycle, uint32_t word0 = 0, uint32_t word1 = 0)
	{
		detail::apply_set_other_modes_words(raster, depth_blend, word0 | (uint32_t(cycle) << 20), word1);
	}

	CoveragePrimitive prim(CoverageShape shape = CoverageShape::Triangle) const
	{
		CoveragePrimitive p;
		p.shape = shape;
		p.raster_flags = raster.flags;
		p.combiner = combiner;
		p.dither = raster.dither;
		p.depth_blend = &depth_blend;
		p.tile = &tile;
		p.color_addr = 0x100000;
		p.color_width = 320;
		p.fb_format = 2; // RGBA5551
		p.depth_addr = 0x300000;
		p.bottom_line = 239;
		return p;
	}
};

bool has(CoverageFeatureMask mask, CoverageFeature feature)
{
	return (mask & coverage_bit(feature)) != 0;
}

// Other-modes word0 bits (SetOtherModes high word).
constexpr uint32_t PerspBit = 1u << 19, DetailBit = 1u << 18, SharpenBit = 1u << 17, LodBit = 1u << 16;
constexpr uint32_t TlutBit = 1u << 15, TlutIa16Bit = 1u << 14, BilinearBit = 1u << 13;
constexpr uint32_t Bilerp0Bit = 1u << 11;
// Word1 bits.
constexpr uint32_t AlphaCvgSelectBit = 1u << 13, CvgTimesAlphaBit = 1u << 12, ZCompareBit = 1u << 4;
constexpr uint32_t AlphaDitherBit = 1u << 1, AlphaCompareBit = 1u << 0;

void test_texel_pipelining_follows_the_cycle_that_runs()
{
	// 1-cycle runs the second combiner cycle: TEXEL1 there is the next pixel's TEXEL0.
	Modes one(CycleType::Cycle1, Bilerp0Bit);
	one.combiner[1].rgb.mul = RGBMul::Texel1;
	auto mask = detail::classify_coverage_primitive(one.prim());
	check(has(mask, CoverageFeature::Cycle1Texel1NextPixel), "1-cycle TEXEL1 is the next-pixel read");
	check(has(mask, CoverageFeature::TexSampled), "a TEXEL1 read samples a texture");
	check(!has(mask, CoverageFeature::Cycle2Cycle2Texel1NextPixel), "no 2-cycle feature in 1-cycle mode");

	// The first combiner cycle does not run in 1-cycle mode.
	Modes idle_first(CycleType::Cycle1);
	idle_first.combiner[0].rgb.mul = RGBMul::Texel0;
	mask = detail::classify_coverage_primitive(idle_first.prim());
	check(!has(mask, CoverageFeature::TexSampled), "1-cycle ignores the first cycle's selectors");

	Modes two(CycleType::Cycle2, Bilerp0Bit);
	two.combiner[0].rgb.muladd = RGBMulAdd::Texel0;
	two.combiner[0].rgb.mulsub = RGBMulSub::Texel1;
	two.combiner[1].rgb.add = RGBAdd::Texel0;
	two.combiner[1].alpha.mul = AlphaMul::Texel1Alpha;
	two.combiner[1].rgb.mul = RGBMul::ShadeAlpha;
	mask = detail::classify_coverage_primitive(two.prim());
	check(has(mask, CoverageFeature::Cycle2Cycle1Texel0), "2-cycle first cycle TEXEL0");
	check(has(mask, CoverageFeature::Cycle2Cycle1Texel1), "2-cycle first cycle TEXEL1");
	check(has(mask, CoverageFeature::Cycle2Cycle2Texel0IsTexel1), "2-cycle second cycle TEXEL0 reads TEXEL1");
	check(has(mask, CoverageFeature::Cycle2Cycle2Texel1NextPixel), "2-cycle second cycle TEXEL1 reads the next pixel");
	check(has(mask, CoverageFeature::Cycle2Cycle2ShadeAlphaNextPixel), "2-cycle second cycle shade alpha");
	check(!has(mask, CoverageFeature::Cycle1Texel1NextPixel), "no 1-cycle feature in 2-cycle mode");

	Modes plain(CycleType::Cycle2);
	plain.combiner[0].rgb.mul = RGBMul::Texel0;
	mask = detail::classify_coverage_primitive(plain.prim());
	check(has(mask, CoverageFeature::Cycle2Cycle1Texel0) && !has(mask, CoverageFeature::Cycle2Cycle2Texel0IsTexel1),
	      "an ordinary 2-cycle texture read is not a pipelined one");
}

void test_lod_detail_and_sharpen_need_lod_and_a_texture()
{
	Modes untextured(CycleType::Cycle2, LodBit | DetailBit);
	auto mask = detail::classify_coverage_primitive(untextured.prim());
	check(!has(mask, CoverageFeature::TexLod) && !has(mask, CoverageFeature::TexDetail),
	      "LOD bits on an untextured primitive count nothing");

	Modes detail_without_lod(CycleType::Cycle2, DetailBit | SharpenBit);
	detail_without_lod.combiner[0].rgb.mul = RGBMul::Texel0;
	mask = detail::classify_coverage_primitive(detail_without_lod.prim());
	check(!has(mask, CoverageFeature::TexDetail) && !has(mask, CoverageFeature::TexSharpen),
	      "detail and sharpen need tex_lod_en");

	Modes lod(CycleType::Cycle2, LodBit | DetailBit | PerspBit | TlutBit | TlutIa16Bit | BilinearBit);
	lod.combiner[0].rgb.mul = RGBMul::Texel0;
	lod.combiner[1].rgb.mul = RGBMul::LODFrac;
	mask = detail::classify_coverage_primitive(lod.prim());
	check(has(mask, CoverageFeature::TexLod) && has(mask, CoverageFeature::TexDetail), "LOD with detail");
	check(!has(mask, CoverageFeature::TexSharpen), "sharpen stays off");
	check(has(mask, CoverageFeature::TexPerspective), "perspective");
	check(has(mask, CoverageFeature::TexTlutIa16) && !has(mask, CoverageFeature::TexTlutRgba16), "IA16 TLUT");
	check(has(mask, CoverageFeature::TexBilinear) && !has(mask, CoverageFeature::TexPoint), "bilinear");
	check(has(mask, CoverageFeature::TexConvertTexel0), "bi_lerp_0 clear converts texel 0");
	check(has(mask, CoverageFeature::CombinerLodFrac), "LOD_FRAC selector");
}

void test_alpha_compare_and_coverage_paths_are_separate()
{
	Modes threshold(CycleType::Cycle1, 0, AlphaCompareBit);
	auto mask = detail::classify_coverage_primitive(threshold.prim());
	check(has(mask, CoverageFeature::AlphaCompareThreshold) && !has(mask, CoverageFeature::AlphaCompareDither),
	      "blend-alpha threshold");
	check(!has(mask, CoverageFeature::CvgTimesAlpha), "alpha compare is not a coverage path");

	Modes dither(CycleType::Cycle2, 0, AlphaCompareBit | AlphaDitherBit);
	mask = detail::classify_coverage_primitive(dither.prim());
	check(has(mask, CoverageFeature::AlphaCompareDither) && has(mask, CoverageFeature::AlphaCompareCycle2),
	      "random threshold in 2-cycle mode");

	Modes cvg(CycleType::Cycle1, 0, CvgTimesAlphaBit | AlphaCvgSelectBit);
	mask = detail::classify_coverage_primitive(cvg.prim());
	check(has(mask, CoverageFeature::CvgTimesAlpha) && has(mask, CoverageFeature::AlphaCvgSelect) &&
	      has(mask, CoverageFeature::CvgTimesAlphaAndSelect), "coverage times alpha with alpha_cvg_sel");
	check(!has(mask, CoverageFeature::AlphaCompareThreshold), "coverage paths are not alpha compare");

	Modes copy(CycleType::Copy, TlutBit, AlphaCompareBit | CvgTimesAlphaBit);
	mask = detail::classify_coverage_primitive(copy.prim(CoverageShape::TextureRectangle));
	check(has(mask, CoverageFeature::AlphaCompareCopy), "copy-mode alpha compare");
	check(!has(mask, CoverageFeature::AlphaCompareThreshold), "copy mode has no threshold compare");
	check(!has(mask, CoverageFeature::CvgTimesAlpha), "copy mode has no coverage path");
	check(has(mask, CoverageFeature::TexTlutRgba16), "copy-mode TLUT");
}

void test_fill_mode_counts_only_the_target()
{
	Modes fill(CycleType::Fill, LodBit, AlphaCompareBit | ZCompareBit);
	const auto mask = detail::classify_coverage_primitive(fill.prim(CoverageShape::FillRectangle));
	check(mask == coverage_bit(CoverageFeature::FbFormat16), "fill mode reports only its color image format");
}

void test_load_byte_ranges()
{
	CoverageLoadInfo tile;
	tile.kind = CoverageLoad::Tile;
	tile.tex_addr = 0x100000;
	tile.tex_width = 320;
	tile.size = TextureSize::Bpp16;
	tile.slo = 0;
	tile.shi = 15 << 2;
	tile.tlo = 2 << 2;
	tile.thi = 3 << 2;
	auto range = detail::coverage_load_byte_range(tile);
	check(range.begin == 0x100000 + 2 * 320 * 2, "tile range starts at its first row");
	check(range.end == 0x100000 + (3 * 320 + 16) * 2, "tile range ends after its last texel");

	CoverageLoadInfo block;
	block.kind = CoverageLoad::Block;
	block.tex_addr = 0x200000;
	block.tex_width = 1;
	block.size = TextureSize::Bpp4;
	block.slo = 0;
	block.shi = 2046;
	range = detail::coverage_load_byte_range(block);
	check(range.begin == 0x200000 && range.end == 0x200000 + 1024, "4bpp block of 2047 texels rounds up");

	block.shi = 2048; // 2049 texels: the renderer drops it
	range = detail::coverage_load_byte_range(block);
	check(range.begin == range.end, "an oversized block reads nothing");

	CoverageLoadInfo tlut;
	tlut.kind = CoverageLoad::Tlut;
	tlut.tex_addr = 0x80000;
	tlut.tex_width = 1;
	tlut.size = TextureSize::Bpp16;
	tlut.slo = 0;
	tlut.shi = 255 << 2;
	range = detail::coverage_load_byte_range(tlut);
	check(range.begin == 0x80000 && range.end == 0x80000 + 512, "a 256-entry TLUT reads 512 bytes");

	tile.thi = 1 << 2; // last row before the first
	range = detail::coverage_load_byte_range(tile);
	check(range.begin == range.end, "an inverted tile reads nothing");
}

CoverageLoadInfo load_at(uint32_t addr)
{
	CoverageLoadInfo load;
	load.kind = CoverageLoad::Block;
	load.tex_addr = addr;
	load.tex_width = 1;
	load.size = TextureSize::Bpp16;
	load.slo = 0;
	load.shi = 63;
	return load;
}

void test_framebuffer_reads_track_current_and_recent_images()
{
	RdpCoverage coverage("unused");
	Modes modes(CycleType::Cycle1, 0, ZCompareBit);
	auto prim = modes.prim();
	coverage.record_primitive(prim); // color 0x100000, 320 x 240 x 2 bytes; depth 0x300000

	coverage.record_load(load_at(0x100000 + 1000));
	coverage.record_load(load_at(0x300000 + 64));
	coverage.record_load(load_at(0x100000 + 320 * 240 * 2)); // just past the drawn extent
	auto reads = coverage.framebuffer_reads();
	check(reads.color_current == 1, "a load inside the current color image");
	check(reads.depth_current == 1, "a load inside the current depth image");
	check(reads.any == 2 && reads.by_load[unsigned(CoverageLoad::Block)] == 2, "a load past the extent misses");

	// Rendering moves to another color image; the first one is now recent.
	prim.color_addr = 0x400000;
	coverage.record_primitive(prim);
	coverage.record_load(load_at(0x100000 + 1000));
	reads = coverage.framebuffer_reads();
	check(reads.color_recent == 1 && reads.color_current == 1, "the previous color image is recent");

	for (uint64_t i = 0; i <= RdpCoverage::RecentFrames; i++)
		coverage.record_frame();
	coverage.record_load(load_at(0x100000 + 1000));
	reads = coverage.framebuffer_reads();
	check(reads.color_recent == 1, "a retired image stops being recent after RecentFrames frames");
	check(coverage.load_count(CoverageLoad::Block) == 5, "every load is counted");
}

void test_shape_cycle_and_hires_paths()
{
	RdpCoverage coverage("unused");
	Modes copy(CycleType::Copy);
	auto prim = copy.prim(CoverageShape::TextureRectangle);
	prim.replacements_attached = true;
	prim.samples_replacement = true;
	coverage.record_primitive(prim);

	Modes one(CycleType::Cycle1);
	one.combiner[1].rgb.mul = RGBMul::Texel0;
	prim = one.prim(CoverageShape::TextureRectangleFlip);
	prim.replacements_attached = true;
	coverage.record_primitive(prim);

	prim = one.prim(CoverageShape::Triangle); // no replacement provider attached
	coverage.record_primitive(prim);

	Modes fill(CycleType::Fill);
	prim = fill.prim(CoverageShape::FillRectangle);
	prim.replacements_attached = true;
	coverage.record_primitive(prim);

	check(coverage.primitives() == 4, "four primitives");
	check(coverage.shape_cycle_count(CoverageShape::TextureRectangle, CoverageCycle::Copy) == 1, "copy rectangle");
	check(coverage.shape_cycle_count(CoverageShape::TextureRectangleFlip, CoverageCycle::Cycle1) == 1,
	      "1-cycle flipped texture rectangle");
	check(coverage.shape_cycle_count(CoverageShape::FillRectangle, CoverageCycle::Fill) == 1, "fill rectangle");
	const auto &hires = coverage.hires_paths();
	check(hires.lookups[3] == 1 && hires.hits[3] == 1, "copy rectangle lookup and hit");
	check(hires.lookups[2] == 1 && hires.hits[2] == 0, "flipped texture rectangle lookup without a hit");
	check(hires.lookups[0] == 0, "draws without a provider and fills are not lookups");
}

void test_json_names_every_counter_and_writes_atomically()
{
	char dir_template[] = "/tmp/rdp-coverage-test-XXXXXX";
	const char *dir = mkdtemp(dir_template);
	check(dir != nullptr, "temporary directory");
	const std::string path = std::string(dir) + "/coverage.json";

	RdpCoverage coverage(path, 2);
	Modes one(CycleType::Cycle1);
	coverage.record_primitive(one.prim());
	check(!coverage.record_frame(), "no periodic write after one frame");
	check(coverage.record_frame(), "a periodic write every two frames");

	CoverageHiresTotals hires;
	hires.load_hits = 7;
	check(coverage.write(hires, 4, true), "write succeeds");
	std::ifstream in(path);
	std::stringstream text;
	text << in.rdbuf();
	const std::string json = text.str();
	check(json.find("\"schema\": \"parallelish-rdp-coverage\"") != std::string::npos, "schema name");
	check(json.find("\"version\": 1") != std::string::npos, "schema version");
	check(json.find("\"frames\": 2") != std::string::npos, "frame count");
	check(json.find("\"upscaling\": 4") != std::string::npos, "upscaling");
	check(json.find("\"final\": true") != std::string::npos, "final flag");
	check(json.find("\"prim.triangle.cycle1\": 1") != std::string::npos, "shape by cycle");
	check(json.find("\"hires.load_hits\": 7") != std::string::npos, "hi-res totals");
	for (unsigned f = 0; f < unsigned(CoverageFeature::Count); f++)
		check(json.find(std::string("\"") + detail::coverage_feature_names[f] + "\": ") != std::string::npos,
		      "every feature is named");
	check(access((path + ".tmp").c_str(), F_OK) != 0, "no temporary file is left");
	std::remove(path.c_str());
	rmdir(dir);
}
}

int main()
{
	test_texel_pipelining_follows_the_cycle_that_runs();
	test_lod_detail_and_sharpen_need_lod_and_a_texture();
	test_alpha_compare_and_coverage_paths_are_separate();
	test_fill_mode_counts_only_the_target();
	test_load_byte_ranges();
	test_framebuffer_reads_track_current_and_recent_images();
	test_shape_cycle_and_hires_paths();
	test_json_names_every_counter_and_writes_atomically();
	std::cout << "PASS emu_unit_rdp_coverage_test" << std::endl;
	return 0;
}
