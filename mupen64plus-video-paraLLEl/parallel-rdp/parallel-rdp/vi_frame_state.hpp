// SPDX-License-Identifier: MIT

#pragma once

#include <stddef.h>
#include <stdint.h>

// The VI scanout's frame-to-frame state, apart from the previous presented image.
//
// The frame counter seeds the gamma-dither noise (vi_scale.frag reseeds with
// it per pixel), so two runs present the same dithered pixels only if their
// counters agree. On hardware the noise is free-running; the counter is this
// renderer's deterministic stand-in.
//
// VideoInterface::scanout() asks begin_scanout() what to do with each VI frame;
// the transitions are those of upstream paraLLEl-RDP's scanout.

namespace RDP
{
struct VIFrameState
{
	// Scanouts with a non-zero origin so far; the next drawn frame's noise seed.
	uint32_t frame_count = 0;
	// frame_count of the last drawn frame, for persisting it over invalid frames.
	uint32_t last_valid_frame_count = 0;
	// The previous scanout with a non-zero origin had TYPE blank.
	bool previous_frame_blank = false;

	enum class Scanout
	{
		NoOrigin,      // VI_ORIGIN is 0: nothing advances, nothing is shown.
		RepeatedBlank, // second blank frame in a row: nothing is shown.
		Invalid,       // no visible width: show the previous image if `persist`.
		Draw           // draw, with gamma dither seeded by `noise_frame`.
	};

	struct Step
	{
		Scanout kind;
		bool persist;
		uint32_t noise_frame;
	};

	// Advances the state for one VI frame. `invalid` is "h_res <= 0 or h_start
	// beyond the scanout width"; `persist_on_invalid` is the scanout option.
	Step begin_scanout(bool origin_zero, bool blank, bool invalid, bool persist_on_invalid)
	{
		if (origin_zero)
			return { Scanout::NoOrigin, false, 0 };

		if (blank && previous_frame_blank)
		{
			frame_count++;
			return { Scanout::RepeatedBlank, false, 0 };
		}
		previous_frame_blank = blank;

		if (invalid)
		{
			frame_count++;
			bool persist = persist_on_invalid && (frame_count - last_valid_frame_count < 4);
			return { Scanout::Invalid, persist, 0 };
		}

		last_valid_frame_count = frame_count;
		return { Scanout::Draw, false, frame_count++ };
	}
};
}
