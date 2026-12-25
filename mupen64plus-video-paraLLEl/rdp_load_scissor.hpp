// SPDX-License-Identifier: MIT
#ifndef PARALLEL_RDP_LOAD_SCISSOR_HPP
#define PARALLEL_RDP_LOAD_SCISSOR_HPP

#include <algorithm>
#include <cstdint>

namespace RDP
{
namespace detail
{
struct ScissorCommand
{
	uint32_t words[2];
};

// The picture the VI registers show, from its top left corner. The height is
// rounded up to 8 lines, since the VI shows a few lines less than games draw
// (237 of 240). An unfiltered interlaced picture has twice its width in VI_WIDTH,
// so that each field takes every other line: what the VI shows of a line tells.
struct ViPicture
{
	uint32_t width, h_start, v_start, x_scale, y_scale;
};

inline ScissorCommand scissor_after_load(const ViPicture &vi)
{
	const uint32_t left = (vi.h_start >> 16) & 0x3ff, right = vi.h_start & 0x3ff;
	const uint32_t shown = right > left ? ((right - left) * (vi.x_scale & 0xfff)) >> 10 : 0;
	const uint32_t top = (vi.v_start >> 16) & 0x3ff, bottom = vi.v_start & 0x3ff;
	uint32_t width = vi.width & 0xfff;
	uint32_t height = bottom > top ? ((bottom - top) / 2 * (vi.y_scale & 0xfff)) >> 10 : 0;
	if (shown && width >= 2 * shown)
	{
		width /= 2;
		height *= 2;
	}
	height = (height + 7) & ~7u;
	// The VI shows nothing (or was never set up): all the RDP can address.
	if (!width || !height)
		width = height = 1023;
	width = std::min(width, 1023u);
	height = std::min(height, 1023u);
	return ScissorCommand{ { 0x2d000000u, width << 14 | height << 2 } };
}

// The game's last SetScissor. A renderer starts with an empty scissor and then
// draws nothing, and some games set theirs only once, at boot. So a renderer
// that starts while a game runs gets the last one again, and a savestate
// without the RDP's registers (PRRG), loaded before the game has set one, gets
// one from the VI registers. A load after that keeps the game's own.
class ScissorKeeper
{
public:
	void observe(const uint32_t *words)
	{
		if (((words[0] >> 24) & 63) == 0x2d)
			give(words[0], words[1]);
	}

	void power_on() { given = false; }

	// A PRRG payload starts with the scissor (CommandProcessor::transfer_registers
	// order: XLO, YLO, XHI, YHI). Null: the load put the registers back to their
	// start values. A payload of an older core can hold those too: a state saved
	// after a load that left the scissor empty. In an `exact` one the game had set
	// none yet, and the run goes on as the saving one did.
	void registers_loaded(const uint8_t *payload, bool exact)
	{
		given = false;
		if (!payload)
			return;
		const auto slot = [payload](unsigned index) {
			return (uint32_t(payload[4 * index]) | uint32_t(payload[4 * index + 1]) << 8) & 0xfff;
		};
		if (exact || (slot(0) | slot(1) | slot(2) | slot(3)))
			give(0x2d000000u | slot(0) << 12 | slot(1), slot(2) << 12 | slot(3));
	}

	// Null when the renderer keeps what it has.
	const uint32_t *loaded(const ViPicture &vi)
	{
		if (given)
			return nullptr;
		const ScissorCommand stand_in = scissor_after_load(vi);
		give(stand_in.words[0], stand_in.words[1]);
		return command.words;
	}

	// Null when the game has not set one yet.
	const uint32_t *for_new_renderer() const { return given ? command.words : nullptr; }

private:
	void give(uint32_t word0, uint32_t word1)
	{
		command.words[0] = word0;
		command.words[1] = word1;
		given = true;
	}

	ScissorCommand command = {};
	bool given = false;
};
}
}

#endif
