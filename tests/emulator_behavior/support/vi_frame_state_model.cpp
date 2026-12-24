// C entry points over one RDP::VIFrameState, standing in for the renderer's
// parallel_get_vi_state()/parallel_set_vi_state() in tests that drive the
// savestate code without Vulkan.
#include "vi_frame_state.hpp"
#include "vi_frame_state_model.h"

static RDP::VIFrameState live;

extern "C" void vi_model_power_on(void)
{
	live = {};
}

extern "C" int vi_model_scanout(int origin_zero, int blank, int invalid, uint32_t *noise_frame)
{
	auto step = live.begin_scanout(origin_zero != 0, blank != 0, invalid != 0, false);
	*noise_frame = step.noise_frame;
	return step.kind == RDP::VIFrameState::Scanout::Draw;
}

extern "C" void vi_model_get(unsigned char *out)
{
	live.encode(out);
}

extern "C" void vi_model_set(const unsigned char *in)
{
	live = RDP::VIFrameState::from_savestate(in);
}

extern "C" size_t vi_model_payload_size(void)
{
	return RDP::VIFrameState::savestate_size;
}
