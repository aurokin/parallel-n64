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

inline Value texture(unsigned slot, unsigned channel, bool swap)
{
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

inline Value rgb(unsigned selector, unsigned operand, const uint8_t *constant,
                 Value combined, Value combined_alpha, unsigned channel, bool swap)
{
	if (selector == 0)
		return combined;
	if (selector == 1 || selector == 2)
		return texture(selector - 1, channel, swap);
	if (selector == 4)
		return Value{0, 1 + channel, 0}; // SHADE RGB.
	if ((operand == 0 || operand == 3) && selector == 6)
		return {256, 0, 0};
	if (operand == 0 && selector == 7)
		return Value{0, 5, 0}; // NOISE.
	if ((operand == 1 && selector == 7) || (operand == 2 && selector == 15))
		return {(int(constant[1]) << 8) | constant[2], 0, 0}; // K4 / K5.
	if (operand == 2)
	{
		if (selector == 7)
			return combined_alpha;
		if (selector == 8 || selector == 9)
			return texture(selector - 8, 3, swap);
		if (selector == 11)
			return Value{0, 4, 0};
		if (selector == 13)
			return Value{0, 6, 0};
	}
	return {constant[channel], 0, 0};
}

inline Value alpha_cycle(const CombinerInputsAlpha &mux, const ConstantCombinerInputs &constants,
                         Value combined, unsigned cycle, bool swap)
{
	return equation(alpha(unsigned(mux.muladd), false, constants.muladd[3], combined, swap),
	                alpha(unsigned(mux.mulsub), false, constants.mulsub[3], combined, swap),
	                alpha(unsigned(mux.mul), true, constants.mul[3], combined, swap),
	                alpha(unsigned(mux.add), false, constants.add[3], combined, swap), 19 + cycle * 4);
}

inline Value rgb_cycle(const CombinerInputsRGB &mux, const ConstantCombinerInputs &constants,
                       Value combined, Value combined_alpha, unsigned channel, unsigned cycle, bool swap)
{
	return equation(rgb(unsigned(mux.muladd), 0, constants.muladd, combined, combined_alpha, channel, swap),
	                rgb(unsigned(mux.mulsub), 1, constants.mulsub, combined, combined_alpha, channel, swap),
	                rgb(unsigned(mux.mul), 2, constants.mul, combined, combined_alpha, channel, swap),
	                rgb(unsigned(mux.add), 3, constants.add, combined, combined_alpha, channel, swap),
	                16 + cycle * 4 + channel);
}

// Fill has no texture and the copy pipe keeps its own alpha-bit rule.
inline bool samples_through_combiner(StaticRasterizationFlags flags)
{
	return (flags & (RASTERIZATION_FILL_BIT | RASTERIZATION_COPY_BIT)) == 0 &&
	       (flags & (RASTERIZATION_USES_TEXEL0_BIT | RASTERIZATION_USES_TEXEL1_BIT |
	                 RASTERIZATION_USES_PIPELINED_TEXEL1_BIT)) != 0;
}

}

// True when no texture reaches an alpha this draw consumes: the final cycle's,
// which blends and scales coverage, and with alpha compare on also cycle 0's
// reference. A render mode that puts coverage in place of the combined alpha
// (alpha_cvg_select without cvg_times_alpha) consumes neither. The console
// never looks at such a texture's alpha, so an empty replacement texel must not
// cut the surface. Muxes are evaluated at draw enqueue with the constants
// uploaded for this draw.
inline bool hires_cutout_preserves_surface(const StaticRasterizationState &state,
                                           const ConstantCombinerInputs (&constants)[2], bool replacements_enabled)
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
	return last.textures == 0 && !(multi && alpha_test && first.textures != 0);
}

// For draws under the HLE alpha kill, whose blend already drops every pixel
// with an empty combined alpha. When no texture reaches RGB, textures only
// shape that alpha, so the combined value decides and one empty sample must
// not: a cross-fade between two masks (Ocarina's name-entry letters, TEXEL1
// faded out over TEXEL0) keeps the mask it shows where the other is empty. RGB
// that depends on a texture keeps the cutout, because packs store black under
// transparent texels.
inline bool hires_combined_alpha_decides(const StaticRasterizationState &state,
                                         const ConstantCombinerInputs (&constants)[2])
{
	using namespace HiresCutout;
	if (!samples_through_combiner(state.flags))
		return false;
	const bool multi = (state.flags & RASTERIZATION_MULTI_CYCLE_BIT) != 0;
	Value first_alpha = multi ? alpha_cycle(state.combiner[0].alpha, constants[0], {}, 0, false) : Value{};
	for (unsigned channel = 0; channel < 3; channel++)
	{
		Value first = multi ? rgb_cycle(state.combiner[0].rgb, constants[0], {}, {}, channel, 0, false) : Value{};
		if (rgb_cycle(state.combiner[1].rgb, constants[1], first, first_alpha, channel, 1, multi).textures != 0)
			return false;
	}
	return true;
}
}
}
