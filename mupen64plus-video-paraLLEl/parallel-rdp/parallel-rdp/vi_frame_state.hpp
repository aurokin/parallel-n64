// SPDX-License-Identifier: MIT

#pragma once

#include <stddef.h>
#include <stdint.h>

// The VI scanout's frame-to-frame state, apart from the previous presented image.
//
// The frame counter seeds the gamma-dither noise (vi_scale.frag reseeds with
// it per pixel), so two runs present the same dithered pixels only if their
// counters agree. On hardware the noise is free-running; the counter is this
// renderer's deterministic stand-in, and like any other machine state it is
// carried in savestates (the "PRVI" chunk, docs/SAVESTATE_FORMAT.md) so a
// loaded state continues the saving run's sequence.
//
// VideoInterface::scanout() asks begin_scanout() what to do with each VI frame;
// the transitions are those of upstream paraLLEl-RDP's scanout, except that
// upstream draws the first of a run of blank frames as RGBA5551.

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
		Blank,         // the VI is off (TYPE 0): nothing is shown.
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

		previous_frame_blank = blank;
		if (blank)
		{
			frame_count++;
			return { Scanout::Blank, false, 0 };
		}

		if (invalid)
		{
			frame_count++;
			bool persist = persist_on_invalid && (frame_count - last_valid_frame_count < 4);
			return { Scanout::Invalid, persist, 0 };
		}

		last_valid_frame_count = frame_count;
		return { Scanout::Draw, false, frame_count++ };
	}

	// Savestate payload, little-endian: frame_count, last_valid_frame_count,
	// flags (bit 0 previous_frame_blank).
	static constexpr uint32_t savestate_version = 1;
	static constexpr size_t savestate_size = 12;

	void encode(uint8_t out[savestate_size]) const
	{
		put32(out + 0, frame_count);
		put32(out + 4, last_valid_frame_count);
		put32(out + 8, previous_frame_blank ? 1u : 0u);
	}

	// Returns false, leaving the state unchanged, for a payload this version
	// does not define (unknown flag bits).
	bool decode(const uint8_t in[savestate_size])
	{
		uint32_t flags = get32(in + 8);
		if (flags & ~1u)
			return false;
		frame_count = get32(in + 0);
		last_valid_frame_count = get32(in + 4);
		previous_frame_blank = (flags & 1u) != 0;
		return true;
	}

	// The state a load restores: the payload's, or a freshly started
	// renderer's when the state has no chunk (`in` is null) or one this
	// version does not define.
	static VIFrameState from_savestate(const uint8_t *in)
	{
		VIFrameState state;
		if (in && !state.decode(in))
			state = {};
		return state;
	}

private:
	static void put32(uint8_t *p, uint32_t v)
	{
		p[0] = uint8_t(v);
		p[1] = uint8_t(v >> 8);
		p[2] = uint8_t(v >> 16);
		p[3] = uint8_t(v >> 24);
	}

	static uint32_t get32(const uint8_t *p)
	{
		return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
	}
};
}
