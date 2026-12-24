// SPDX-License-Identifier: MIT
//
// Whether a primitive's interpolated X range leaves the rasterizer's precision.

#pragma once

#include <stdint.h>

namespace RDP::detail
{
// After shifting down, X has 12 bits signed: the range is [-2048, 2047], taken
// as [-2047, 2047] to match the binning shader. Edges outside 32 bits arrive
// clamped, so either end can be INT32_MIN, which has no absolute value.
inline bool x_range_overflows(int32_t start_x, int32_t end_x, int scaling)
{
	const int32_t limit = 2047 * scaling;
	return start_x < -limit || start_x > limit || end_x < -limit || end_x > limit;
}
}
