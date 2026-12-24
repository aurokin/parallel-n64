#include <cstdlib>
#include <iostream>
#include <vector>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_hires_cutout_policy.hpp"

// The draw kinds of ADR-0018's table: which ones never consume a texture's
// alpha and keep their surface, and which ones are cut by their combined alpha.

using namespace RDP;

namespace
{
CombinerInputsRGB rgb(unsigned a, unsigned b, unsigned c, unsigned d)
{
	return {RGBMulAdd(a), RGBMulSub(b), RGBMul(c), RGBAdd(d)};
}

CombinerInputsAlpha alpha(unsigned a, unsigned b, unsigned c, unsigned d)
{
	return {AlphaAddSub(a), AlphaAddSub(b), AlphaMul(c), AlphaAddSub(d)};
}

struct Case
{
	const char *name;
	bool expected;
	StaticRasterizationState state = {};
	DepthBlendState blend = {};
	ConstantCombinerInputs constants[2] = {};
};

constexpr unsigned Texel0 = RASTERIZATION_USES_TEXEL0_BIT;
constexpr unsigned Texel1 = RASTERIZATION_USES_TEXEL1_BIT;
constexpr unsigned PipelinedTexel1 = RASTERIZATION_USES_PIPELINED_TEXEL1_BIT;
constexpr unsigned TwoCycle = RASTERIZATION_MULTI_CYCLE_BIT;
constexpr unsigned AlphaTest = RASTERIZATION_ALPHA_TEST_BIT;
constexpr unsigned CoverageAsAlpha = RASTERIZATION_ALPHA_CVG_SELECT_BIT;
constexpr unsigned CoverageTimesAlpha = RASTERIZATION_CVG_TIMES_ALPHA_BIT;

constexpr BlendModes OVER_MEMORY = {BlendMode1A::PixelColor, BlendMode1B::PixelAlpha,
                                    BlendMode2A::MemoryColor, BlendMode2B::MemoryAlpha};
constexpr BlendModes OPAQUE = {BlendMode1A::PixelColor, BlendMode1B::Zero,
                               BlendMode2A::PixelColor, BlendMode2B::One};
constexpr BlendModes NOOP = {BlendMode1A::PixelColor, BlendMode1B::PixelAlpha,
                             BlendMode2A::PixelColor, BlendMode2B::InvPixelAlpha};
constexpr BlendModes FOG = {BlendMode1A::FogColor, BlendMode1B::ShadeAlpha,
                            BlendMode2A::PixelColor, BlendMode2B::InvPixelAlpha};

const auto ONE = alpha(6, 6, 7, 6);
const auto SHADE = alpha(7, 7, 7, 4);
const auto CONSTANT = alpha(7, 7, 7, 7);
const auto TEXEL0 = alpha(7, 7, 7, 1);
const auto COMBINED = alpha(7, 7, 7, 0);
const auto TEXTURE = rgb(8, 8, 16, 1);
const auto LIT_TEXTURE = rgb(1, 8, 4, 7);
const auto DECAL = rgb(1, 4, 8, 4);
const auto PASS = rgb(8, 8, 16, 0);

Case one_cycle(const char *name, bool expected, CombinerInputsRGB color, CombinerInputsAlpha opacity,
               unsigned flags = Texel0)
{
	Case test = {name, expected};
	test.state.flags = flags | RASTERIZATION_SAMPLE_MODE_BIT;
	test.state.combiner[1] = {color, opacity};
	test.blend.blend_cycles[0] = test.blend.blend_cycles[1] = OVER_MEMORY;
	return test;
}

Case two_cycle(const char *name, bool expected, CombinerInputsRGB color0, CombinerInputsAlpha opacity0,
               CombinerInputsRGB color1, CombinerInputsAlpha opacity1, unsigned flags = Texel0)
{
	Case test = one_cycle(name, expected, color1, opacity1, flags | TwoCycle);
	test.state.combiner[0] = {color0, opacity0};
	return test;
}

Case blended(Case test, BlendModes first, BlendModes second)
{
	test.blend.blend_cycles[0] = first;
	test.blend.blend_cycles[1] = second;
	return test;
}

bool unread(const Case &test, bool replacements_enabled)
{
	return detail::hires_texture_alpha_unread(
	    test.state, test.constants,
	    detail::hires_blender_reads_alpha(test.blend, (test.state.flags & TwoCycle) != 0), replacements_enabled);
}

template <typename Policy>
bool check(const char *what, const std::vector<Case> &cases, const Policy &policy)
{
	for (const auto &test : cases)
	{
		if (policy(test) != test.expected)
		{
			std::cerr << "FAIL: " << what << ": " << test.name << " expected " << test.expected << '\n';
			return false;
		}
	}
	return true;
}
}

int main()
{
	std::vector<Case> cases;

	// Kept: no texture reaches a consumed alpha, whatever RGB does.
	cases.push_back(one_cycle("opaque lit texture (Batman Beyond's figures)", true, LIT_TEXTURE, ONE));
	cases.push_back(one_cycle("opaque plain texture", true, TEXTURE, ONE));
	cases.push_back(one_cycle("texture blended by SHADE alpha", true, TEXTURE, SHADE));
	cases.push_back(one_cycle("captured Boo decal / ENV alpha", true, DECAL, CONSTANT));
	cases.push_back(one_cycle("RGB masked by another texture's alpha", true, rgb(1, 4, 9, 4), CONSTANT,
	                          Texel0 | PipelinedTexel1));
	cases.push_back(one_cycle("TEXEL1 alone", true, rgb(8, 8, 16, 2), ONE, PipelinedTexel1));
	cases.push_back(two_cycle("captured PLAY-OOT-001 shell", true, rgb(8, 8, 1, 7), ONE, rgb(0, 8, 4, 7), ONE));
	cases.push_back(two_cycle("COMBINED carries an independent alpha", true, TEXTURE, SHADE, PASS, COMBINED));
	cases.push_back(two_cycle("RGB reads COMBINED alpha", true, TEXTURE, TEXEL0, rgb(0, 8, 7, 4), ONE));
	cases.push_back(one_cycle("alpha compare on a texture-free alpha", true, TEXTURE, SHADE, Texel0 | AlphaTest));
	cases.push_back(one_cycle("texture conversion", true, TEXTURE, ONE, Texel0 | RASTERIZATION_CONVERT_ONE_BIT));

	// Kept: the texture alpha is selected but has no effect.
	cases.push_back(two_cycle("coverage replaces the alpha (Carnivale's player character)", true, LIT_TEXTURE, TEXEL0,
	                          PASS, COMBINED, Texel0 | CoverageAsAlpha));
	cases.push_back(one_cycle("coverage replaces the compared alpha", true, TEXTURE, TEXEL0,
	                          Texel0 | CoverageAsAlpha | AlphaTest));
	cases.push_back(one_cycle("texture alpha multiplied by zero", true, DECAL, alpha(6, 6, 1, 6)));
	cases.push_back(one_cycle("equal alpha constants cancel", true, DECAL, alpha(7, 7, 1, 6)));
	cases.back().constants[1].muladd[3] = cases.back().constants[1].mulsub[3] = 80;
	cases.push_back(cases.back());
	cases.back().name = "unequal alpha constants under equal selectors do not cancel";
	cases.back().expected = false;
	cases.back().constants[1].mulsub[3] = 40;
	cases.push_back(two_cycle("dead first-cycle alpha", true, TEXTURE, TEXEL0, PASS, ONE));

	// Kept: the render mode reads no combined alpha. A texture times a faint
	// SHADE or PRIM alpha would otherwise vanish as a whole.
	cases.push_back(blended(one_cycle("opaque blend", true, TEXTURE, alpha(1, 7, 4, 7)), OPAQUE, OVER_MEMORY));
	cases.push_back(blended(one_cycle("colour mixed with itself", true, TEXTURE, TEXEL0), NOOP, OVER_MEMORY));
	cases.push_back(blended(two_cycle("fog by SHADE alpha, then opaque", true, LIT_TEXTURE, alpha(1, 7, 4, 7),
	                                  PASS, COMBINED), FOG, OPAQUE));
	cases.push_back(blended(one_cycle("opaque blend, coverage times alpha", false, TEXTURE, TEXEL0,
	                                  Texel0 | CoverageTimesAlpha), OPAQUE, OPAQUE));
	cases.push_back(blended(one_cycle("opaque blend, alpha compare", false, TEXTURE, TEXEL0,
	                                  Texel0 | AlphaTest), OPAQUE, OPAQUE));
	cases.push_back(blended(two_cycle("opaque blend, compare reads a first-cycle texture alpha", false, TEXTURE, TEXEL0,
	                                  PASS, ONE, Texel0 | AlphaTest), OPAQUE, OPAQUE));
	cases.push_back(blended(two_cycle("first blender cycle reads the alpha", false, TEXTURE, TEXEL0,
	                                  PASS, COMBINED), OVER_MEMORY, OPAQUE));
	cases.push_back(blended(two_cycle("second blender cycle reads the alpha", false, TEXTURE, TEXEL0,
	                                  PASS, COMBINED), FOG, OVER_MEMORY));

	// Cut by the combined alpha: a texture reaches the alpha that blends, covers
	// or is compared.
	cases.push_back(one_cycle("ordinary sprite", false, TEXTURE, TEXEL0));
	cases.push_back(one_cycle("texture alpha scales coverage", false, TEXTURE, TEXEL0, Texel0 | CoverageTimesAlpha));
	cases.push_back(one_cycle("texture alpha scales the coverage used as alpha", false, TEXTURE, TEXEL0,
	                          Texel0 | CoverageAsAlpha | CoverageTimesAlpha));
	cases.push_back(one_cycle("sprite faded by SHADE", false, TEXTURE, alpha(1, 7, 4, 7)));
	cases.push_back(two_cycle("redraw effect TEXEL0 * TEXEL1 * SHADE (ADR-0018 dark boxes)", false,
	                          rgb(1, 8, 2, 7), TEXEL0, rgb(0, 8, 4, 7), COMBINED, Texel0 | Texel1));
	cases.push_back(two_cycle("alpha compare reads a first-cycle texture alpha", false, TEXTURE, TEXEL0, PASS, ONE,
	                          Texel0 | AlphaTest));
	cases.push_back(two_cycle("cross-faded pictures", false, rgb(2, 1, 10, 1), alpha(2, 1, 6, 1), PASS, COMBINED,
	                          Texel0 | Texel1));
	cases.push_back(one_cycle("alpha from one of two textures", false, rgb(1, 8, 2, 7), TEXEL0,
	                          Texel0 | PipelinedTexel1));
	cases.push_back(two_cycle("this pixel's alpha less the next pixel's", false, TEXTURE, TEXEL0, PASS,
	                          alpha(0, 2, 4, 6), Texel0 | PipelinedTexel1));
	cases.push_back(two_cycle("the next pixel's alpha", false, TEXTURE, ONE, PASS, alpha(7, 7, 7, 2),
	                          Texel0 | PipelinedTexel1));
	cases.push_back(one_cycle("inverted texture alpha", false, TEXTURE, alpha(6, 1, 6, 7)));
	cases.back().constants[1].mul[3] = 255;
	for (unsigned texel : {1u, 2u})
	{
		for (unsigned operand = 0; operand < 4; operand++)
		{
			auto test = one_cycle("every alpha operand is read", false, DECAL, alpha(7, 7, 4, 7), Texel0 | PipelinedTexel1);
			auto &mux = test.state.combiner[1].alpha;
			if (operand == 0) mux.muladd = AlphaAddSub(texel);
			if (operand == 1) mux.mulsub = AlphaAddSub(texel);
			if (operand == 2)
			{
				mux.muladd = AlphaAddSub::One;
				mux.mul = AlphaMul(texel);
			}
			if (operand == 3) mux.add = AlphaAddSub(texel);
			cases.push_back(test);
		}
	}

	// Outside the rule: these pipes never reach the combiner.
	cases.push_back(one_cycle("copy pipe", false, TEXTURE, ONE, Texel0 | RASTERIZATION_COPY_BIT));
	cases.push_back(one_cycle("fill pipe", false, TEXTURE, ONE, Texel0 | RASTERIZATION_FILL_BIT));

	if (!check("texture alpha unread", cases, [](const Case &test) {
		    return unread(test, true);
	    }))
		return EXIT_FAILURE;
	for (const auto &test : cases)
	{
		if (unread(test, false))
		{
			std::cerr << "FAIL: inert without replacements: " << test.name << '\n';
			return EXIT_FAILURE;
		}
	}

	std::cout << "emu_unit_hires_cutout_policy_test: PASS (" << cases.size() << " cases)\n";
}
