// SPDX-License-Identifier: MIT
//
// Which primitives count as covering the whole scissor width because their
// edges leave the rasterizer's precision (rdp_x_range.hpp), at every upscaling
// factor. The renderer sizes a batch by it: an edge at INT32_MIN taken as in
// range made it count no tiles for a primitive that may cover the screen.
#include <climits>
#include <cstdio>
#include <initializer_list>

#include "mupen64plus-video-paraLLEl/parallel-rdp/parallel-rdp/rdp_x_range.hpp"

int main()
{
	unsigned failures = 0;
	for (int scaling : { 1, 2, 4, 8 })
	{
		const int edge = 2047 * scaling;
		const struct { int start, end; bool overflows; } cases[] = {
			{ 0, 0, false }, { -edge, edge, false }, { edge, -edge, false },
			{ -edge - 1, 0, true }, { 0, edge + 1, true }, { edge + 1, edge + 1, true }, { -edge - 1, -edge - 1, true },
			{ INT_MIN, INT_MIN, true }, { INT_MIN, 0, true }, { 0, INT_MIN, true },
			{ INT_MAX, INT_MAX, true }, { INT_MIN, INT_MAX, true },
		};
		for (const auto &c : cases)
			if (RDP::detail::x_range_overflows(c.start, c.end, scaling) != c.overflows)
			{
				fprintf(stderr, "FAIL: %dx, X from %d to %d\n", scaling, c.start, c.end);
				failures++;
			}
	}
	printf("x range: %u failures\n", failures);
	return failures ? 1 : 0;
}
