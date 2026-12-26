#include <cmath>
#include <cstdlib>
#include <iostream>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/shaders/hires_addressing.h"

namespace
{
void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

void check_texel(int texel, int level_dim, int period, int mode, int expected, const char *message)
{
	const int actual = hires_address_texel(texel, level_dim, period, mode);
	if (actual != expected)
	{
		std::cerr << "FAIL: " << message << " texel " << texel << " expected " << expected
		          << " got " << actual << '\n';
		std::exit(1);
	}
}

// Existing power-of-two cases have exactly representable subtexel phases.
float position_at_scale(int coord, bool native_bilinear, bool linear, float scale, bool clamp, int extent)
{
	auto tap = hires_tap_position(coord, native_bilinear, linear, int(scale * 32), 32, clamp, extent);
	return float(tap.base) + float(tap.phase) / 256.0f;
}

// Bilinear tap pair of a native bilinear draw, composed as texture.h does.
void bilinear_taps(int coord_fp5, float scale, int level_dim, int period, int mode, int &p0, int &p1)
{
	const float position = position_at_scale(coord_fp5, true, true, scale, false, level_dim);
	const int base = int(std::floor(position));
	p0 = hires_address_texel(base, level_dim, period, mode);
	p1 = hires_address_texel(base + 1, level_dim, period, mode);
}

// Nearest replacement texel of a point-sampled draw (texel i covers [i, i + 1)).
int point_texel(int coord_fp5, float scale, bool clamp_bit, int extent, int level_dim, int period, int mode)
{
	const float position = position_at_scale(coord_fp5, false, false, scale, clamp_bit, extent);
	return hires_address_texel(int(std::floor(position)), level_dim, period, mode);
}
}

int main()
{
	// Copy addressing is covered by emu_unit_hires_copy_addressing_test.
	for (int original : { 1, 3, 10, 320, 65535 })
		for (int level : { 1, 7, 31, 4096, 65535 })
			for (int coord : { -65535, -33, -32, -1, 0, 1, 31, 32, 32767, 1048575 })
				for (bool linear : { false, true })
				{
					auto tap = hires_scaled_tap(coord, level, original, linear);
					long long n = 8LL * coord * level;
					long long phase = n / original - (n % original < 0 ? 1 : 0) - (linear ? 128 : 0);
					check(tap.base * 256LL + tap.phase == phase && tap.phase >= 0 && tap.phase < 256,
					      "fixed-point taps must match the full-width rational floor");
				}
	check(hires_address_period(15, 65535, 1) == 2147450880, "maximum mask period");
	check_texel(-2, 65535, 2147450880, HIRES_ADDRESS_MIRROR, 1, "wide mirrored period");

	// The trilinear second level derives its taps from the first level's when
	// that level's dimension is even. Pack dimensions are mostly not powers of
	// two (224x280 halves to 112x140, 56x70, 28x35), so cover even NPOT sizes.
	for (int original : { 1, 3, 8, 32, 56, 70, 320, 65535 })
		for (int level : { 2, 4, 6, 30, 70, 112, 140, 224, 280, 4096, 65534 })
			for (int coord = -2112; coord <= 2112; coord++)
			{
				const int c = coord * 37 + (coord & 31);
				const HiresTap expected = hires_scaled_tap(c, level / 2, original, true);
				const HiresTap next = hires_next_level_tap(hires_scaled_tap(c, level, original, true));
				if (next.base != expected.base || next.phase != expected.phase)
				{
					std::cerr << "FAIL: next-level tap coord " << c << " level " << level << " original "
					          << original << " expected " << expected.base << '+' << expected.phase << " got "
					          << next.base << '+' << next.phase << '\n';
					std::exit(1);
				}
			}

	// A bilinear pair resolves both texels with one division; it must equal
	// two hires_address_texel calls in every mode, across period boundaries
	// and on both sides of zero.
	for (int mode : { HIRES_ADDRESS_CLAMP, HIRES_ADDRESS_WRAP, HIRES_ADDRESS_MIRROR })
		for (int period : { 1, 2, 3, 4, 7, 32, 35, 128, 2147450880 })
			for (int level_dim : { 1, 2, 4, 35, 128, 65535 })
			{
				const int reach = period < 200 ? 3 * period + 3 : 300;
				for (int i = -reach; i <= reach; i++)
					for (int texel : { i, period < 200 ? i : 2147450880 - 151 + i % 151, -1 - (2147450880 - 151) + i % 151 })
					{
						if (texel == 2147483647)
							continue;
						const HiresTexelPair pair = hires_address_texel_pair(texel, level_dim, period, mode);
						const int first = hires_address_texel(texel, level_dim, period, mode);
						const int second = hires_address_texel(texel + 1, level_dim, period, mode);
						if (pair.first != first || pair.second != second)
						{
							std::cerr << "FAIL: texel pair mode " << mode << " period " << period << " level "
							          << level_dim << " texel " << texel << " expected " << first << ',' << second
							          << " got " << pair.first << ',' << pair.second << '\n';
							std::exit(1);
						}
					}
			}

	// Center an output pixel before reconstructing point-sampled art. Deltas
	// are the RDP's fp5 attributes with 16 interpolation fraction bits.
	const int texel_step = 32 << 16;
	check((hires_point_center_offset(texel_step, 0, 0) >> 16) == 16,
	      "1x unit mapping advances half a native texel to the output center");
	check((hires_point_center_offset(texel_step, 0, 2) >> 16) == 4,
	      "4x unit mapping advances an eighth of a native texel");
	check((hires_point_center_offset(texel_step / 2, 0, 0) >> 16) == 8,
	      "a magnified UI glyph uses its actual half-pixel footprint");
	check((hires_point_center_offset(0, -texel_step, 0) >> 16) == -16,
	      "general triangles retain signed derivatives before perspective division");
	check((hires_point_center_offset(texel_step / 2, texel_step / 4, 0) >> 16) == 12,
	      "sheared mappings include both screen derivatives");
	// Filtered rectangles: the native coordinate belongs to the native pixel's centre.
	check(hires_filtered_rectangle_offset(texel_step, -texel_step, 0) == 0, "a filtered rectangle does not move at 1x");
	check((hires_filtered_rectangle_offset(texel_step, 0, 1) >> 16) == -8 &&
	      (hires_filtered_rectangle_offset(texel_step, 0, 2) >> 16) == -12 &&
	      (hires_filtered_rectangle_offset(-texel_step, 0, 2) >> 16) == 12,
	      "a filtered rectangle's first output pixel lies before the native centre, against the signed step");
	check((hires_filtered_rectangle_offset(texel_step / 2, 0, 2) >> 16) == -6,
	      "a magnified filtered rectangle goes back by half its step");
	check(hires_filtered_rectangle_offset(4 * texel_step, 0, 0) == 0 &&
	      (hires_filtered_rectangle_offset(2 * texel_step, 0, 2) >> 16) == -8 &&
	      (hires_filtered_rectangle_offset(0, -2 * texel_step, 2) >> 16) == 8 &&
	      (hires_filtered_rectangle_offset(4 * texel_step, 0, 2) >> 16) == 0,
	      "a minified filtered rectangle starts at its first texel's edge, not before it");
	const int center_1x = 3 * 32 + (hires_point_center_offset(texel_step, 0, 0) >> 16);
	const int center_4x = 3 * 32 + (hires_point_center_offset(texel_step, 0, 2) >> 16);
	check(position_at_scale(center_1x, false, true, 1.0f, false, 32) == 3.0f,
	      "minified point art samples one mip texel's center, not two glyph cells");
	check(position_at_scale(center_4x, false, true, 4.0f, false, 32) == 12.0f,
	      "4x point art samples the first replacement texel's center");

	// A tiled logo uses separate images with a native wrap period. At its
	// first output pixel, an edge-centered tap would blend the opposite edge
	// of this image into the neighboring tile. Centering makes the tap exact.
	const int first_center = hires_point_center_offset(texel_step, 0, 2) >> 16;
	const float first_position = position_at_scale(first_center, false, true, 4.0f, false, 32);
	const float last_position = position_at_scale(31 * 32 + 24 + first_center, false, true, 4.0f, false, 32);
	check(first_position == 0.0f && last_position == 127.0f,
	      "abutting 4x point tiles reconstruct their first and last texel centers");
	check(hires_address_texel(int(first_position), 128, 128, HIRES_ADDRESS_WRAP) == 0 &&
	      hires_address_texel(int(last_position), 128, 128, HIRES_ADDRESS_WRAP) == 127,
	      "tile-boundary samples do not fetch the opposite edge of a wrapping image");

	// Review's 32-native/128-replacement strip, including both reflected
	// origins used by games and the half-texel positive origin (F1/F2).
	for (int scaling_log2 : {0, 2})
	{
		const int scale = 1 << scaling_log2;
		for (bool reflected : {false, true})
			for (int phase : {0, reflected ? 31 : 16})
			{
				const int origin = (reflected ? 31 * 32 : 0) + phase;
				const int delta = reflected ? -texel_step : texel_step;
				const int bias = hires_point_rectangle_origin_bias(origin, delta, 0);
				for (int j = 0; j < 32 * scale; j++)
				{
					const int coordinate = origin + (reflected ? -1 : 1) * j * (32 / scale)
						+ (hires_point_center_offset(delta, 0, scaling_log2) >> 16) + bias;
					const float position = position_at_scale(coordinate, false, true, 4.0f, false, 32);
					const float expected = scaling_log2 == 0 ?
						(reflected ? 125.5f - 4.0f * j : 1.5f + 4.0f * j) :
						float(reflected ? 127 - j : j);
					check(position == expected, "point rectangles traverse all 32 texels without opposite-edge taps");
				}
			}
	}
	check(hires_point_rectangle_origin_bias(16, 0, 0) == 0,
	      "constant axes retain their authored phase");
	check(hires_point_rectangle_origin_bias(31 * 32 + 31, 0, -texel_step) == 1,
	      "swapped rectangle axes use the same negative origin rebase");
	for (int delta : {texel_step / 2, texel_step * 2, -texel_step / 2, -texel_step * 2})
	{
		const int bias = hires_point_rectangle_origin_bias(16, delta, 0);
		const int expected_bias = delta < 0 ? 16 : -16;
		check(bias == expected_bias, "rectangle origin rebase does not alter signed texture rate");
		check(hires_point_rectangle_origin_bias(16, 0, delta) == bias,
		      "rectangle origin reconstruction is independent of screen axis");
	}

	check(hires_address_mode(0, false, false, 32) == HIRES_ADDRESS_CLAMP, "unmasked axis clamps");
	check(hires_address_mode(5, true, false, 32) == HIRES_ADDRESS_CLAMP,
	      "clamp bit within one period clamps");
	check(hires_address_mode(5, true, false, 64) == HIRES_ADDRESS_WRAP,
	      "clamp bit beyond one period still wraps inside the range");
	check(hires_address_mode(5, false, true, 32) == HIRES_ADDRESS_MIRROR, "mirror bit mirrors");

	check(hires_address_extent(0, 31 * 4) == 32 && hires_address_extent(2 * 4, 9 * 4 + 3) == 8,
	      "extent counts whole texels between 10.2 SetTileSize bounds");

	// Footprint conventions at 4x: native texel 3 spans replacement texels 12..15.
	// Point sampling covers [3, 4); bilinear centers it on 3 and blends with
	// its neighbors outside [2.5, 3.5).
	check(position_at_scale(3 * 32, false, false, 4.0f, false, 32) == 12.0f,
	      "point-sampled nearest fetch starts the texel's block at its origin");
	check(position_at_scale(3 * 32 + 16, true, true, 4.0f, false, 32) == 15.5f,
	      "bilinear taps reach the block edge half a native texel past the center");
	check(position_at_scale(3 * 32, true, true, 4.0f, false, 32) == 13.5f,
	      "bilinear taps center the native texel on its replacement block");
	check(position_at_scale(3 * 32, false, true, 4.0f, false, 32) == 11.5f,
	      "filtered point-sampled draws center taps on replacement texels");

	check(hires_address_period(5, 256, 32) == 256, "32-texel period scales to the 256-texel image");
	check(hires_address_period(5, 128, 32) == 128, "period follows the mip level");
	check(hires_address_period(5, 256, 64) == 128, "period smaller than the keyed image");
	check(hires_address_period(0, 200, 50) == 200, "unmasked period is the image");

	check_texel(256, 256, 256, HIRES_ADDRESS_WRAP, 0, "wrap past the right edge");
	check_texel(-1, 256, 256, HIRES_ADDRESS_WRAP, 255, "wrap before the left edge");
	check_texel(-257, 256, 256, HIRES_ADDRESS_WRAP, 255, "wrap several periods negative");
	check_texel(256, 256, 256, HIRES_ADDRESS_CLAMP, 255, "clamp past the right edge");
	check_texel(-3, 256, 256, HIRES_ADDRESS_CLAMP, 0, "clamp before the left edge");
	const int mirrored[] = { 0, 1, 2, 3, 3, 2, 1, 0, 0, 1 };
	for (int i = 0; i < 10; i++)
		check_texel(i, 4, 4, HIRES_ADDRESS_MIRROR, mirrored[i], "mirror alternates direction");
	check_texel(-1, 4, 4, HIRES_ADDRESS_MIRROR, 0, "mirror reflects before the left edge");
	check_texel(-5, 4, 4, HIRES_ADDRESS_MIRROR, 3, "mirror reflects several periods negative");

	// SM64 Hazy Maze Cave: a 32-texel wrapping tile with a 256-texel
	// replacement. Taps across the native wrap continue at the image start;
	// native-space wrap clamped them to the last column.
	int p0 = 0, p1 = 0;
	bilinear_taps(31 * 32 + 24, 8.0f, 256, 256, HIRES_ADDRESS_WRAP, p0, p1);
	check(p0 == 1 && p1 == 2, "taps past the wrap boundary continue at the image start");
	bilinear_taps(31 * 32 + 30, 8.0f, 256, 256, HIRES_ADDRESS_WRAP, p0, p1);
	check(p0 == 3 && p1 == 4, "wrap keeps advancing through the image start");
	bilinear_taps(-16, 8.0f, 256, 256, HIRES_ADDRESS_WRAP, p0, p1);
	check(p0 == 255 && p1 == 0, "wrap blends the last and first columns at the seam");

	// Paper Mario title logo: a clamped 2-row point-sampled strip with an
	// 8-row replacement. The N64 clamp pins the second row to its origin;
	// replacement addressing must still step through all four of its rows.
	for (int quarter = 0; quarter < 8; quarter++)
		check(point_texel(quarter * 8, 4.0f, true, 2, 8, 8, HIRES_ADDRESS_CLAMP) == quarter,
		      "clamped strip advances one replacement row per quarter texel");
	check(point_texel(3 * 32, 4.0f, true, 2, 8, 8, HIRES_ADDRESS_CLAMP) == 7,
	      "clamped strip holds its last replacement row past the extent");
	check(point_texel(-32, 4.0f, true, 2, 8, 8, HIRES_ADDRESS_CLAMP) == 0,
	      "clamped strip holds its first replacement row before the origin");
	check(position_at_scale(-32, false, false, 1.0f, false, 2) == -1.0f,
	      "unclamped positions pass through for wrap/mirror addressing");

	// A clamped tile spanning two 32-texel repeats still wraps inside its
	// range, but past the extent it must hold the final repeat's last texel
	// rather than wrap to the next repeat's origin.
	check(hires_address_mode(5, true, false, 64) == HIRES_ADDRESS_WRAP, "multi-repeat clamp wraps inside");
	check(point_texel(40 * 32, 1.0f, true, 64, 32, 32, HIRES_ADDRESS_WRAP) == 8,
	      "multi-repeat clamp wraps inside its range");
	check(point_texel(70 * 32, 1.0f, true, 64, 32, 32, HIRES_ADDRESS_WRAP) == 31,
	      "multi-repeat clamp holds the final repeat's last texel past the extent");
	check(point_texel(64 * 32, 4.0f, true, 64, 128, 128, HIRES_ADDRESS_WRAP) == 127,
	      "multi-repeat clamp holds the last replacement texel at the exact extent");
	const float edge = position_at_scale(70 * 32, true, true, 1.0f, true, 64);
	check(edge == 63.0f, "bilinear clamp centers on the last texel without a neighbor weight");
	check(position_at_scale(0, true, true, 0.25f, true, 2) == 0.0f,
	      "a minified clamp limit cannot fall below the first texel");

	// The footprint clamp of a replaced texture rectangle (hires_footprint_taps).
	// Native texels [2, 10) at r = 2: linear taps stay in [4, 19], so the right
	// tap of the last position (texel 20, the next native texel's block) has
	// weight 0; nearest reads texels 4..19.
	{
		auto at = [](HiresTap tap) { return tap.base * 256 + tap.phase; };
		const HiresFootprintTaps linear = hires_footprint_taps(2, 10, 32, 16, true);
		check(at(linear.lo) == 4 * 256 && at(linear.hi) == 19 * 256, "linear footprint of texels 2..9 at r = 2");
		const HiresTap past = hires_scaled_tap((9 * 32 + 16) + 16, 32, 16, true); // native bilinear past texel 9
		check(at(past) > at(linear.hi) && at(hires_footprint_clamp_tap(past, linear)) == 19 * 256,
		      "a tap reaching the next native texel's block is clamped to the last texel");
		const HiresTap inside = hires_scaled_tap(5 * 32 + 16, 32, 16, true);
		check(at(hires_footprint_clamp_tap(inside, linear)) == at(inside), "a tap inside the footprint is unchanged");
		const HiresFootprintTaps nearest = hires_footprint_taps(2, 10, 32, 16, false);
		check(nearest.lo.base == 4 && nearest.hi.base == 19, "nearest footprint of texels 2..9 at r = 2");
		// r = 3/2: texels [1, 3) cover replacement [1.5, 4.5). Linear taps stay in
		// [1.5, 3.5]; nearest reads texels 1..4, the ones that overlap it.
		const HiresFootprintTaps third = hires_footprint_taps(1, 3, 24, 16, true);
		check(at(third.lo) == 384 && at(third.hi) == 3 * 256 + 128, "linear footprint at r = 3/2");
		const HiresFootprintTaps third_nearest = hires_footprint_taps(1, 3, 24, 16, false);
		check(third_nearest.lo.base == 1 && third_nearest.hi.base == 4, "nearest footprint at r = 3/2");
		// A pack below the native size: one native texel is half a replacement
		// texel, and the low bound wins.
		const HiresFootprintTaps narrow = hires_footprint_taps(3, 4, 8, 16, true);
		check(at(hires_footprint_clamp_tap(hires_scaled_tap(0, 8, 16, true), narrow)) == at(narrow.lo),
		      "a footprint narrower than the filter holds the low bound");
		// Native texel bounds from the native samples' coordinates.
		check(hires_footprint_lo_texel(2 * 32 + 31) == 2 && hires_footprint_lo_texel(-1) == -1,
		      "the low texel is the floor of the smallest coordinate");
		check(hires_footprint_hi_texel(9 * 32, false) == 10 && hires_footprint_hi_texel(9 * 32, true) == 10,
		      "an integer largest coordinate ends the footprint after its texel");
		check(hires_footprint_hi_texel(9 * 32 + 1, false) == 10 && hires_footprint_hi_texel(9 * 32 + 1, true) == 11,
		      "a fractional largest coordinate takes the next texel under the native bilinear filter only");
	}

	std::cout << "emu_unit_hires_addressing_test: PASS\n";
	return 0;
}
