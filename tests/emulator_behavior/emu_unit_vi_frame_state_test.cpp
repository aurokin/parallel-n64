// The VI scanout's frame state decides the gamma-dither noise seed of every
// drawn frame. Its transitions are upstream paraLLEl-RDP's scanout bookkeeping.
#include "vi_frame_state.hpp"

#undef NDEBUG
#include <assert.h>
#include <stdint.h>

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
}

int main()
{
	transitions_match_upstream();
	return 0;
}
