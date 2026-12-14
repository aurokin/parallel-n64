// Copy-mode replacement addressing: each output subpixel samples its centre.
// The shader includes the same header, so these checks run the production
// arithmetic without a GPU.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <numeric>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/shaders/hires_addressing.h"

namespace
{
int failures = 0;

void check(bool condition, const char *message)
{
	if (!condition)
	{
		failures++;
		std::cerr << "FAIL: " << message << '\n';
	}
}

const int SCALING_LOG2S[] = { 0, 1, 2, 3 }; // 1x, 2x, 4x and 8x, every factor the core exposes

// Replacement texel of copy subpixel j of native texel s, as texture.h composes it.
int copy_texel(int texel, int subpixel, int scaling_log2, int orig_dim, int level_dim)
{
	return hires_copy_texel(hires_copy_subpixel_position(texel, subpixel, scaling_log2), level_dim, orig_dim);
}

// The decided rule in 64-bit integers: floor((2 * (s * k + j) + 1) * r_num / (2 * k * r_den)).
int64_t centred_reference(int texel, int subpixel, int scaling_log2, int orig_dim, int level_dim)
{
	const int64_t k = int64_t(1) << scaling_log2;
	const int64_t numerator = (2 * (texel * k + subpixel) + 1) * int64_t(level_dim);
	const int64_t denominator = 2 * k * orig_dim;
	return numerator / denominator;
}

// Expected values derived by hand from the rule above. Integer ratios repeat
// per native texel as s * r + pattern(j); 3/2 repeats every two texels.
struct MappingRow
{
	const char *name;
	int orig_dim;
	int level_dim;
	int scaling_log2;
	int texel;
	int expected[8];
};

const MappingRow mapping_table[] = {
	{ "r=1", 10, 10, 0, 0, { 0 } },
	{ "r=1", 10, 10, 0, 1, { 1 } },
	{ "r=1", 10, 10, 1, 1, { 1, 1 } },
	{ "r=1", 10, 10, 2, 1, { 1, 1, 1, 1 } },
	{ "r=1", 10, 10, 3, 1, { 1, 1, 1, 1, 1, 1, 1, 1 } },

	{ "r=2", 10, 20, 0, 0, { 1 } },
	{ "r=2", 10, 20, 0, 1, { 3 } },
	{ "r=2", 10, 20, 1, 0, { 0, 1 } },
	{ "r=2", 10, 20, 1, 1, { 2, 3 } },
	{ "r=2", 10, 20, 2, 0, { 0, 0, 1, 1 } },
	{ "r=2", 10, 20, 2, 1, { 2, 2, 3, 3 } },
	{ "r=2", 10, 20, 3, 0, { 0, 0, 0, 0, 1, 1, 1, 1 } },
	{ "r=2", 10, 20, 3, 1, { 2, 2, 2, 2, 3, 3, 3, 3 } },

	{ "r=3", 10, 30, 0, 0, { 1 } },
	{ "r=3", 10, 30, 0, 1, { 4 } },
	{ "r=3", 10, 30, 1, 0, { 0, 2 } },
	{ "r=3", 10, 30, 1, 1, { 3, 5 } },
	{ "r=3", 10, 30, 2, 0, { 0, 1, 1, 2 } },
	{ "r=3", 10, 30, 2, 1, { 3, 4, 4, 5 } },
	{ "r=3", 10, 30, 3, 0, { 0, 0, 0, 1, 1, 2, 2, 2 } },
	{ "r=3", 10, 30, 3, 1, { 3, 3, 3, 4, 4, 5, 5, 5 } },

	{ "r=4", 10, 40, 0, 0, { 2 } },
	{ "r=4", 10, 40, 0, 1, { 6 } },
	{ "r=4", 10, 40, 1, 0, { 1, 3 } },
	{ "r=4", 10, 40, 1, 1, { 5, 7 } },
	{ "r=4", 10, 40, 2, 0, { 0, 1, 2, 3 } },
	{ "r=4", 10, 40, 2, 1, { 4, 5, 6, 7 } },
	{ "r=4", 10, 40, 3, 0, { 0, 0, 1, 1, 2, 2, 3, 3 } },
	{ "r=4", 10, 40, 3, 1, { 4, 4, 5, 5, 6, 6, 7, 7 } },

	{ "30->60", 30, 60, 0, 29, { 59 } },
	{ "30->60", 30, 60, 1, 29, { 58, 59 } },
	{ "30->60", 30, 60, 2, 29, { 58, 58, 59, 59 } },
	{ "30->60", 30, 60, 3, 29, { 58, 58, 58, 58, 59, 59, 59, 59 } },

	{ "41->82", 41, 82, 0, 40, { 81 } },
	{ "41->82", 41, 82, 1, 40, { 80, 81 } },
	{ "41->82", 41, 82, 2, 20, { 40, 40, 41, 41 } },
	{ "41->82", 41, 82, 2, 40, { 80, 80, 81, 81 } },
	{ "41->82", 41, 82, 3, 40, { 80, 80, 80, 80, 81, 81, 81, 81 } },

	{ "28->84", 28, 84, 0, 27, { 82 } },
	{ "28->84", 28, 84, 1, 27, { 81, 83 } },
	{ "28->84", 28, 84, 2, 27, { 81, 82, 82, 83 } },
	{ "28->84", 28, 84, 3, 27, { 81, 81, 81, 82, 82, 83, 83, 83 } },

	{ "r=3/2", 2, 3, 0, 0, { 0 } },
	{ "r=3/2", 2, 3, 0, 1, { 2 } },
	{ "r=3/2", 2, 3, 1, 0, { 0, 1 } },
	{ "r=3/2", 2, 3, 1, 1, { 1, 2 } },
	{ "r=3/2", 2, 3, 2, 0, { 0, 0, 0, 1 } },
	{ "r=3/2", 2, 3, 2, 1, { 1, 2, 2, 2 } },
	{ "r=3/2", 2, 3, 3, 0, { 0, 0, 0, 0, 0, 1, 1, 1 } },
	{ "r=3/2", 2, 3, 3, 1, { 1, 1, 1, 2, 2, 2, 2, 2 } },
	{ "20->30", 20, 30, 2, 19, { 28, 29, 29, 29 } },
};

void check_mapping_table()
{
	for (const MappingRow &row : mapping_table)
	{
		const int k = 1 << row.scaling_log2;
		for (int j = 0; j < k; j++)
		{
			const int actual = copy_texel(row.texel, j, row.scaling_log2, row.orig_dim, row.level_dim);
			if (actual != row.expected[j])
			{
				failures++;
				std::cerr << "FAIL: mapping " << row.name << " k=" << k << " s=" << row.texel << " j=" << j
				          << " expected " << row.expected[j] << " got " << actual << '\n';
			}
		}
	}
}

// Every native texel and subpixel, against the 64-bit form of the rule.
void check_rule_exhaustively()
{
	bool all_equal = true;
	for (int orig = 1; orig <= 48; orig++)
		for (int level = 1; level <= 48; level++)
			for (int log2 : SCALING_LOG2S)
				for (int s = 0; s < orig; s++)
					for (int j = 0; j < (1 << log2); j++)
						all_equal &= copy_texel(s, j, log2, orig, level) ==
						             centred_reference(s, j, log2, orig, level);
	check(all_equal, "copy texels must equal floor((2(sk+j)+1) r_num / (2 k r_den)) for every size up to 48");
}

void check_identity_at_one()
{
	for (int log2 : SCALING_LOG2S)
	{
		bool identity = true;
		for (int dim : { 1, 2, 3, 10, 28, 30, 41, 296, 1023 })
			for (int s = 0; s < dim; s++)
				for (int j = 0; j < (1 << log2); j++)
					identity &= copy_texel(s, j, log2, dim, dim) == s;
		check(identity, log2 == 0 ? "a 1x pack must reproduce the native texel at k=1" :
		                log2 == 1 ? "a 1x pack must reproduce the native texel at k=2" :
		                log2 == 2 ? "a 1x pack must reproduce the native texel at k=4" :
		                            "a 1x pack must reproduce the native texel at k=8");
	}
}

// At r = 2 the native texel's two replacement texels each take half of its
// subpixels: the left half shows 2s and the right half 2s + 1. With one
// subpixel per native pixel the centre is their shared edge, and the
// half-open rule takes 2s + 1, as the point path does.
void check_centred_at_two()
{
	for (int log2 : SCALING_LOG2S)
	{
		const int k = 1 << log2;
		bool centred = true;
		for (int dim : { 1, 10, 30, 41, 296 })
			for (int s = 0; s < dim; s++)
				for (int j = 0; j < k; j++)
				{
					const int expected = k == 1 ? 2 * s + 1 : 2 * s + (2 * j >= k ? 1 : 0);
					centred &= copy_texel(s, j, log2, dim, 2 * dim) == expected;
				}
		check(centred, log2 == 0 ? "a 2x pack at k=1 takes the upper texel at the centre edge" :
		               log2 == 1 ? "a 2x pack must split each native texel evenly at k=2" :
		               log2 == 2 ? "a 2x pack must split each native texel evenly at k=4" :
		                           "a 2x pack must split each native texel evenly at k=8");
	}
}

// For an integer ratio without edge hits, subpixels j and k - 1 - j sit
// symmetrically about the native centre (s + 1/2) * r.
void check_symmetric_about_centre()
{
	bool symmetric = true;
	for (int r = 1; r <= 12; r++)
		for (int log2 : SCALING_LOG2S)
		{
			const int k = 1 << log2;
			if (r % (2 * k) == 0)
				continue;
			for (int s = 0; s < 6; s++)
				for (int j = 0; j < k; j++)
					symmetric &= copy_texel(s, j, log2, 6, 6 * r) + copy_texel(s, k - 1 - j, log2, 6, 6 * r) ==
					             r * (2 * s + 1) - 1;
		}
	check(symmetric, "integer ratios must place subpixels symmetrically about the native texel centre");
}

// The header's claim: with r = p / q in lowest terms, some centre lands on a
// replacement edge if and only if 2k divides p. Where none can, a centre
// moved by one fixed-point step either way keeps its texel, so the result
// does not hinge on the last bit.
void check_edge_condition()
{
	bool claim_holds = true;
	bool off_edge_stable = true;
	for (int orig = 1; orig <= 48; orig++)
		for (int level = 1; level <= 48; level++)
			for (int log2 : SCALING_LOG2S)
			{
				const int k = 1 << log2;
				const int p = level / std::gcd(level, orig);
				bool any_edge = false;
				for (int s = 0; s < orig; s++)
					for (int j = 0; j < k; j++)
					{
						const int64_t numerator = (2 * (int64_t(s) * k + j) + 1) * level;
						const bool edge = numerator % (2 * int64_t(k) * orig) == 0;
						any_edge |= edge;
						if (!edge)
						{
							const int position = hires_copy_subpixel_position(s, j, log2);
							const int texel = hires_copy_texel(position, level, orig);
							off_edge_stable &= hires_copy_texel(position - 1, level, orig) == texel &&
							                   hires_copy_texel(position + 1, level, orig) == texel;
						}
					}
				claim_holds &= any_edge == (p % (2 * k) == 0);
			}
	check(claim_holds, "a centre lands on a replacement edge exactly when 2k divides the reduced numerator");
	check(off_edge_stable, "off-edge centres must keep their texel one fixed-point step either way");
}

// Vertical copy placement. Span setup hands each upscaled row the T at its
// top edge: with a unit T step that is T + row / k. Adding half a row must
// give the same centre as the horizontal rule, so both axes place a
// replacement identically.
void check_t_axis()
{
	const int unit_line_step = 32 << 16; // dT/de of one texel per line, fp5 with 16 interpolation bits
	bool matches_s = true;
	for (int log2 : SCALING_LOG2S)
		for (int t = -4; t <= 40; t++)
			for (int row = 0; row < (1 << log2); row++)
			{
				const int top_fp5 = 32 * t + row * (32 >> log2);
				matches_s &= hires_copy_line_position(top_fp5, unit_line_step, log2, 0) ==
				             hires_copy_subpixel_position(t, row, log2);
			}
	check(matches_s, "a unit-step copy row must sample the same centre as copy subpixel j");

	// The 2x-pack rows at 4x: 2t, 2t, 2t + 1, 2t + 1, never shifted up a row.
	bool rows_centred = true;
	for (int t = 0; t < 30; t++)
		for (int row = 0; row < 4; row++)
		{
			const int position = hires_copy_line_position(32 * t + 8 * row, unit_line_step, 2, 0);
			rows_centred &= hires_copy_texel(position, 60, 30) == 2 * t + (row >= 2 ? 1 : 0);
		}
	check(rows_centred, "a 2x pack must split each native line evenly at k=4");

	// Two lines per texel (dT/dy = 1/2) at 4x: each row covers 1/8 texel.
	// Line 0 covers [0, 1/2), the first replacement texel of a 2x pack.
	const int half_line_step = 16 << 16;
	for (int row = 0; row < 4; row++)
	{
		const int position = hires_copy_line_position(4 * row, half_line_step, 2, 0);
		check(position == (2 * row + 1) * (HIRES_COPY_ONE / 16), "a half-texel step centres rows at (2j+1)/16");
		check(hires_copy_texel(position, 20, 10) == 0, "line 0 of a half-step copy shows replacement texel 0");
		check(hires_copy_texel(hires_copy_line_position(16 + 4 * row, half_line_step, 2, 0), 20, 10) == 1,
		      "line 1 of a half-step copy shows replacement texel 1");
	}

	// A tile shift of 1 halves T and its step; a shift of 15 doubles them.
	check(hires_copy_line_position(16, unit_line_step, 0, 1) == HIRES_COPY_ONE / 2 + HIRES_COPY_ONE / 4,
	      "tile shift scales the half-row step");
	check(hires_copy_line_position(64, unit_line_step, 0, 15) == 2 * HIRES_COPY_ONE + HIRES_COPY_ONE,
	      "a left tile shift scales the half-row step up");

	// Snapped draws sample once per native line, at its centre.
	check(hires_copy_line_position(32 * 5, unit_line_step, 0, 0) == 5 * HIRES_COPY_ONE + HIRES_COPY_ONE / 2,
	      "a snapped copy row samples the native line centre");

	// A vertically flipped rectangle: T starts at texel 31 and decreases one
	// texel per line. Native line 0 shows texel 31, so every row of it must
	// sample inside texel 31's block, top row nearest its high edge. Without
	// the rebase, the rows would centre in texel 30.
	const int origin = 31 * 32;
	const int rebase = hires_point_rectangle_origin_bias(origin, 0, -unit_line_step);
	check(rebase == 32, "a decreasing T rebases to the high edge of its texel");
	for (int log2 : SCALING_LOG2S)
	{
		const int k = 1 << log2;
		bool inside = true;
		bool mirrored = true;
		for (int line = 0; line < 8; line++)
			for (int row = 0; row < k; row++)
			{
				const int top_fp5 = origin - 32 * line - row * (32 >> log2);
				const int position = hires_copy_line_position(top_fp5 + rebase, -unit_line_step, log2, 0);
				inside &= hires_copy_texel(position, 32, 32) == 31 - line;
				// 2x pack: the top half of the line shows the upper replacement texel.
				mirrored &= hires_copy_texel(position, 64, 32) == 2 * (31 - line) + (2 * row < k ? 1 : 0);
			}
		if (k > 1)
			check(mirrored, "a decreasing T places a 2x pack upside down within each native line");
		check(inside, "a decreasing T keeps every row inside the native texel the line shows");
	}

	// A positive T origin with a fraction (5.5) rebases to the texel's low
	// edge, so line 0 centres in texel 5 like an integer origin.
	const int fractional = 5 * 32 + 16;
	const int low = hires_point_rectangle_origin_bias(fractional, 0, unit_line_step);
	check(low == -16, "an increasing T rebases to the low edge of its texel");
	for (int row = 0; row < 4; row++)
		check(hires_copy_line_position(fractional + 8 * row + low, unit_line_step, 2, 0) ==
		      hires_copy_subpixel_position(5, row, 2),
		      "a fractional T origin centres rows like an integer origin");
}

// Masked copies wrap per native texel. A mirrored texel shows the mirror
// image: subpixel j of mirrored texel n samples what subpixel k - 1 - j of
// the reflected texel samples, and at an edge hit it takes the other side.
void check_mask_and_mirror()
{
	bool mirrored = true;
	bool wrapped = true;
	for (int log2 : SCALING_LOG2S)
	{
		const int k = 1 << log2;
		for (int n = 0; n < 16; n++)
			for (int j = 0; j < k; j++)
			{
				const int position = hires_copy_subpixel_position(n, j, log2);
				const int reflected = (n & 4) ? 3 - (n & 3) : (n & 3);
				const int mirror_j = (n & 4) ? k - 1 - j : j;
				const int remapped = hires_copy_remap_position(position, 2, true);
				mirrored &= hires_copy_texel(remapped, 12, 4) == copy_texel(reflected, mirror_j, log2, 4, 12);
				wrapped &= hires_copy_remap_position(position, 2, false) ==
				           hires_copy_subpixel_position(n & 3, j, log2);
			}
	}
	check(mirrored, "mirrored copy subpixels must sample the reflected subpixel (r=3, no edge hits)");
	check(wrapped, "masked copy positions wrap per native texel and keep their subpixel");

	// k=1 with a 2x pack: native texel 1 takes its upper half (3); its mirror
	// image, coordinate 6 in a 4-texel mirror, shows the lower half of texel 1.
	check(hires_copy_texel(hires_copy_remap_position(hires_copy_subpixel_position(1, 0, 0), 2, true), 8, 4) == 3,
	      "unmirrored edge hit takes the upper texel");
	check(hires_copy_texel(hires_copy_remap_position(hires_copy_subpixel_position(6, 0, 0), 2, true), 8, 4) == 2,
	      "mirrored edge hit takes the mirror image, the lower texel");
}

// Clamp at the image and exact results across the supported range.
void check_range()
{
	check(hires_copy_texel(-1, 13, 10) == 0 && hires_copy_texel(0, 13, 10) == 0, "copy clamps before the image");
	check(hires_copy_texel(10 * HIRES_COPY_ONE, 13, 10) == 12 && hires_copy_texel(1 << 29, 13, 10) == 12,
	      "copy clamps past the image");
	check(copy_texel(-1, 3, 2, 10, 20) == 0, "a negative texel clamps to the first replacement texel");

	bool exact = true;
	for (int orig : { 1, 2, 3, 7, 296, 1000, 32767, 65535 })
		for (int level : { 1, 2, 3, 13, 592, 4096, 32768, 65535 })
		{
			const int64_t limit = std::min<int64_t>(int64_t(orig) * HIRES_COPY_ONE, int64_t(1) << 29);
			for (int64_t position : { int64_t(1), int64_t(HIRES_COPY_ONE - 1), int64_t(HIRES_COPY_ONE),
			                          limit / 3, limit / 2 + 12345, limit - HIRES_COPY_ONE / 2, limit - 1 })
			{
				if (position <= 0 || position >= limit)
					continue;
				const int64_t expected = std::min<int64_t>(position * level / (int64_t(orig) * HIRES_COPY_ONE), level - 1);
				exact &= hires_copy_texel(int(position), level, orig) == expected;
			}
		}
	check(exact, "copy texels must equal the 64-bit floor for 16-bit dimensions");
}
}

int main()
{
	check_mapping_table();
	check_rule_exhaustively();
	check_identity_at_one();
	check_centred_at_two();
	check_symmetric_about_centre();
	check_edge_condition();
	check_t_axis();
	check_mask_and_mirror();
	check_range();

	if (failures != 0)
	{
		std::cerr << "emu_unit_hires_copy_addressing_test: " << failures << " failure(s)\n";
		return 1;
	}
	std::cout << "emu_unit_hires_copy_addressing_test: PASS\n";
	return 0;
}
