#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>

using uint = unsigned;
int findMSB(uint v)
{
	int bit = -1;
	for (; v; v >>= 1)
		bit++;
	return bit;
}

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/shaders/hires_mip_filter.h"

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

// One red channel of two straight-alpha mip samples, after bilinear weighting.
void check_red(uint r0, uint a0, uint r1, uint a1, uint fraction, uint red, uint alpha)
{
	uint color = hires_mip_mix((r0 * a0) << 16, (r1 * a1) << 16, fraction);
	uint opacity = hires_mip_mix(a0 << 16, a1 << 16, fraction);
	check(hires_straight_channel(color, opacity) == red, "alpha-weighted mip color");
	check(((opacity + 32768u) >> 16) == alpha, "mip opacity must round half up");
}
}

int main()
{
	check_red(0, 0, 255, 255, 128, 255, 128);
	check_red(255, 255, 0, 0, 128, 255, 128);
	check_red(255, 255, 0, 64, 128, 204, 160);
	check_red(255, 255, 0, 255, 64, 191, 255);
	check_red(255, 128, 0, 128, 64, 191, 128);
	check_red(255, 0, 0, 0, 128, 0, 0);
	check_red(0, 0, 255, 16, 128, 255, 8);
	check_red(255, 255, 255, 255, 255, 255, 255);

	// Check the shader's split product against a full-width reference at
	// byte boundaries and near the maximum premultiplied sum.
	for (uint a : { 0u, 127u, 65535u, 255u << 16, 65025u << 16 })
		for (uint b : { 1u, 255u, 65537u, (65025u << 16) - 1u })
			for (uint f = 0; f <= 256; f++)
			{
				uint64_t sum = uint64_t(a) * (256 - f) + uint64_t(b) * f;
				check(hires_mip_mix(a, b, f) == (sum + 128) / 256, "mip interpolation precision");
			}

	check(hires_lod_q8(0, 4096, 1, 1) == 0, "constant axes must use the base level");
	check(hires_lod_q8(128, 320, 320, 4) == 0, "unit footprint");
	check(hires_lod_q8(512, 320, 320, 4) == 512, "exact power of two");
	for (uint delta : { 1u, 31u, 32u, 511u, 65535u, 65536u, 131071u })
		for (uint level : { 1u, 13u, 160u, 4096u, 65535u })
			for (uint orig : { 1u, 3u, 320u, 65535u })
				for (uint scale : { 1u, 2u, 4u, 8u })
				{
					double rho = double(delta) * level / (32 * orig * scale);
					int expected = rho > 1 ? int(std::log2(rho) * 256) : 0;
					int actual = int(hires_lod_q8(delta, level, orig, scale));
					check(std::abs(actual - expected) <= 1, "LOD must stay within one Q8 step");
				}

	std::cout << "emu_unit_hires_mip_filter_test: PASS\n";
	return 0;
}
