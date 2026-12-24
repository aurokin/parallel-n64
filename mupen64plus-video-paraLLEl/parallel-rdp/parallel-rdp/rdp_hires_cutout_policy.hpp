// SPDX-License-Identifier: MIT

#pragma once

#include "rdp_data_structures.hpp"

namespace RDP
{
namespace detail
{
namespace HiresCutout
{
// A literal or a symbolic channel, with the physical texture inputs it needs.
// Distinct resolved constants must stay distinct even though normalization gives
// them the same selector. Symbols let (SHADE - SHADE) cancel without knowing its
// per-pixel value; arbitrary arithmetic retains its dependencies conservatively.
struct Value
{
	int literal;
	unsigned symbol;
	unsigned textures;

	Value(int literal_ = 0, unsigned symbol_ = 0, unsigned textures_ = 0)
	    : literal(literal_), symbol(symbol_), textures(textures_)
	{
	}
};

inline int sign_extend_9(int value)
{
	return ((value & 511) ^ 256) - 256;
}

inline int expand(int value)
{
	return sign_extend_9(value - 128) + 128;
}

inline Value equation(Value a, Value b, Value c, Value d, unsigned symbol)
{
	const bool equal = a.symbol == b.symbol && (a.symbol != 0 || expand(a.literal) == expand(b.literal));
	if (equal || (c.symbol == 0 && sign_extend_9(c.literal) == 0))
	{
		if (d.symbol == 0)
			d.literal = expand(d.literal);
		return d;
	}
	if ((a.symbol | b.symbol | c.symbol | d.symbol) == 0)
	{
		int product = (expand(a.literal) - expand(b.literal)) * sign_extend_9(c.literal) + 128;
		int rounded = product >= 0 ? product / 256 : -((-product + 255) / 256);
		return {rounded + expand(d.literal), 0, 0};
	}
	return {0, symbol, a.textures | b.textures | c.textures | d.textures};
}

// In the second cycle (swap) TEXEL0 is this pixel's TEXEL1, and TEXEL1 is the
// next pixel's TEXEL0: the same texture as the first cycle's TEXEL0 but another
// texel, so it has a symbol of its own and never cancels against that one.
inline Value texture(unsigned slot, unsigned channel, bool swap)
{
	if (swap && slot == 1)
		return {0, 24 + channel, 1u << 0};
	slot ^= unsigned(swap);
	return {0, 8 + slot * 4 + channel, 1u << slot};
}

inline Value alpha(unsigned selector, bool multiplier, uint8_t constant, Value combined, bool swap)
{
	if (selector == 1 || selector == 2)
		return texture(selector - 1, 3, swap);
	if (selector == 4)
		return Value{0, 4, 0}; // SHADE alpha.
	if (!multiplier && selector == 0)
		return combined;
	if (!multiplier && selector == 6)
		return {256, 0, 0}; // ONE is nine-bit in the combiner.
	if (multiplier && selector == 0)
		return Value{0, 6, 0}; // LOD fraction.
	return {constant, 0, 0};
}

inline Value alpha_cycle(const CombinerInputsAlpha &mux, const ConstantCombinerInputs &constants,
                         Value combined, unsigned cycle, bool swap)
{
	return equation(alpha(unsigned(mux.muladd), false, constants.muladd[3], combined, swap),
	                alpha(unsigned(mux.mulsub), false, constants.mulsub[3], combined, swap),
	                alpha(unsigned(mux.mul), true, constants.mul[3], combined, swap),
	                alpha(unsigned(mux.add), false, constants.add[3], combined, swap), 19 + cycle * 4);
}

// Fill has no texture and the copy pipe keeps its own alpha-bit rule.
inline bool samples_through_combiner(StaticRasterizationFlags flags)
{
	return (flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT)) == 0 &&
	       (flags & (RASTERIZATION_USES_TEXEL0_BIT | RASTERIZATION_USES_TEXEL1_BIT |
	                 RASTERIZATION_USES_PIPELINED_TEXEL1_BIT)) != 0;
}

}

// True when a blender cycle in use weighs a colour by the combined alpha. Only
// the first factor selects it (the second one can only invert the first), and
// a colour mixed with itself by alpha and 1 - alpha is that colour.
inline bool hires_blender_reads_alpha(const DepthBlendState &depth_blend, bool multi_cycle)
{
	const auto reads = [](const BlendModes &cycle) {
		const bool same_colour = unsigned(cycle.blend_1a) == unsigned(cycle.blend_2a);
		return cycle.blend_1b == BlendMode1B::PixelAlpha &&
		       !(same_colour && cycle.blend_2b == BlendMode2B::InvPixelAlpha);
	};
	return reads(depth_blend.blend_cycles[0]) || (multi_cycle && reads(depth_blend.blend_cycles[1]));
}

// True when no texture reaches an alpha this draw consumes: the final cycle's,
// where the blender, cvg_times_alpha or alpha compare reads it, and with alpha
// compare on also cycle 0's reference. A render mode that puts coverage in
// place of the combined alpha (alpha_cvg_select without cvg_times_alpha)
// consumes neither. The console never looks at such a texture's alpha, so it
// must not cut the surface. Every other draw is cut where its combined alpha is
// empty (ADR-0018). Muxes are evaluated at draw enqueue with the constants
// uploaded for this draw.
inline bool hires_texture_alpha_unread(const StaticRasterizationState &state,
                                       const ConstantCombinerInputs (&constants)[2],
                                       bool blender_reads_alpha, bool replacements_enabled)
{
	using namespace HiresCutout;
	if (!replacements_enabled || !samples_through_combiner(state.flags))
		return false;
	if ((state.flags & (RASTERIZATION_ALPHA_CVG_SELECT_BIT | RASTERIZATION_CVG_TIMES_ALPHA_BIT)) ==
	    RASTERIZATION_ALPHA_CVG_SELECT_BIT)
		return true;
	const bool multi = (state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0;
	const bool alpha_test = (state.flags & RASTERIZATION_ALPHA_TEST_BIT) != 0;
	Value first = multi ? alpha_cycle(state.combiner[0].alpha, constants[0], {}, 0, false) : Value{};
	Value last = alpha_cycle(state.combiner[1].alpha, constants[1], first, 1, multi);
	const bool last_consumed = blender_reads_alpha || alpha_test ||
	                           (state.flags & RASTERIZATION_CVG_TIMES_ALPHA_BIT) != 0;
	return !(last_consumed && last.textures != 0) && !(multi && alpha_test && first.textures != 0);
}
}
}
