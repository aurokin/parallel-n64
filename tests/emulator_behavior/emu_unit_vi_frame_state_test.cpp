// The VI scanout's frame state decides the gamma-dither noise seed of every
// drawn frame. A state encoded at any frame and decoded into a fresh instance
// must hand the shaders the same seeds as the run that never stopped; a fresh
// instance on its own (what a loading process had before the PRVI chunk) does
// not. The transitions are upstream paraLLEl-RDP's scanout bookkeeping.
#include "vi_frame_state.hpp"

#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <vector>

using RDP::VIFrameState;
using Scanout = VIFrameState::Scanout;

namespace
{
enum class Frame { NoOrigin, Draw, Blank, Invalid };

struct Outcome
{
	Scanout kind;
	bool persist;
	uint32_t noise_frame;
	bool operator==(const Outcome &o) const
	{
		return kind == o.kind && persist == o.persist && noise_frame == o.noise_frame;
	}
};

Outcome scan(VIFrameState &state, Frame frame)
{
	auto step = state.begin_scanout(frame == Frame::NoOrigin, frame == Frame::Blank,
	                                frame == Frame::Invalid, true);
	return { step.kind, step.persist, step.noise_frame };
}

// Boot frames without an origin, then play with a blanked stretch and a short
// and a long invalid stretch, so every transition happens on both sides of a split.
std::vector<Frame> program()
{
	std::vector<Frame> frames(3, Frame::NoOrigin);
	for (int i = 0; i < 40; i++)
		frames.push_back(Frame::Draw);
	frames.insert(frames.end(), { Frame::Blank, Frame::Blank, Frame::Blank, Frame::Draw,
	                              Frame::Invalid, Frame::Invalid, Frame::Draw,
	                              Frame::Invalid, Frame::Invalid, Frame::Invalid, Frame::Invalid, Frame::Invalid,
	                              Frame::Blank, Frame::Draw, Frame::Draw });
	return frames;
}

void transitions_match_upstream()
{
	VIFrameState s;
	// No origin: nothing advances.
	assert(scan(s, Frame::NoOrigin) == (Outcome{ Scanout::NoOrigin, false, 0 }));
	assert(s.frame_count == 0);
	assert(scan(s, Frame::Draw) == (Outcome{ Scanout::Draw, false, 0 }));
	assert(scan(s, Frame::Draw) == (Outcome{ Scanout::Draw, false, 1 }));
	// A first blank frame is drawn (upstream forces RGBA5551); a second is not, but counts.
	assert(scan(s, Frame::Blank) == (Outcome{ Scanout::Draw, false, 2 }));
	assert(scan(s, Frame::Blank) == (Outcome{ Scanout::RepeatedBlank, false, 0 }));
	assert(s.frame_count == 4 && s.previous_frame_blank);
	assert(scan(s, Frame::Draw) == (Outcome{ Scanout::Draw, false, 4 }));
	assert(!s.previous_frame_blank && s.last_valid_frame_count == 4);
	// Invalid frames keep showing the last drawn one while fewer than four
	// frames have counted since it (it counted at its own end): two frames.
	assert(scan(s, Frame::Invalid) == (Outcome{ Scanout::Invalid, true, 0 }));
	assert(scan(s, Frame::Invalid) == (Outcome{ Scanout::Invalid, true, 0 }));
	assert(scan(s, Frame::Invalid) == (Outcome{ Scanout::Invalid, false, 0 }));
	assert(scan(s, Frame::Invalid) == (Outcome{ Scanout::Invalid, false, 0 }));
	assert(scan(s, Frame::Draw) == (Outcome{ Scanout::Draw, false, 9 }));
	// Without the persist option nothing persists.
	auto step = s.begin_scanout(false, false, true, false);
	assert(step.kind == Scanout::Invalid && !step.persist);
}

void restored_state_continues_the_sequence()
{
	const auto frames = program();
	std::vector<Outcome> uninterrupted;
	{
		VIFrameState s;
		for (auto f : frames)
			uninterrupted.push_back(scan(s, f));
	}

	bool fresh_diverges_somewhere = false;
	for (size_t split = 0; split <= frames.size(); split++)
	{
		VIFrameState saving;
		for (size_t i = 0; i < split; i++)
			scan(saving, frames[i]);
		uint8_t payload[VIFrameState::savestate_size];
		saving.encode(payload);

		// A fresh process: a renderer that ran boot frames of its own, then the load.
		VIFrameState loading;
		scan(loading, Frame::NoOrigin);
		loading = VIFrameState::from_savestate(payload);
		VIFrameState fresh;

		for (size_t i = split; i < frames.size(); i++)
		{
			assert(scan(loading, frames[i]) == uninterrupted[i]);
			if (!(scan(fresh, frames[i]) == uninterrupted[i]))
				fresh_diverges_somewhere = true;
		}
	}
	// Without the carried state the seeds restart at zero: the defect.
	assert(fresh_diverges_somewhere);
}

void missing_or_unknown_payload_restores_a_fresh_state()
{
	VIFrameState s;
	for (int i = 0; i < 5; i++)
		scan(s, Frame::Draw);
	uint8_t payload[VIFrameState::savestate_size];
	s.encode(payload);
	// Little-endian frame_count, last_valid_frame_count, flags.
	assert(payload[0] == 5 && payload[4] == 4 && payload[8] == 0);

	auto none = VIFrameState::from_savestate(nullptr);
	assert(none.frame_count == 0 && none.last_valid_frame_count == 0 && !none.previous_frame_blank);

	payload[8] = 2; // a flag this version does not define
	auto unknown = VIFrameState::from_savestate(payload);
	assert(unknown.frame_count == 0 && !unknown.previous_frame_blank);

	payload[8] = 1;
	auto blank = VIFrameState::from_savestate(payload);
	assert(blank.frame_count == 5 && blank.previous_frame_blank);
}
}

int main()
{
	transitions_match_upstream();
	restored_state_continues_the_sequence();
	missing_or_unknown_payload_restores_a_fresh_state();
	return 0;
}
