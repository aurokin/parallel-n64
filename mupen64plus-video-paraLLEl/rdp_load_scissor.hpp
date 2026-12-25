// SPDX-License-Identifier: MIT
#ifndef PARALLEL_RDP_LOAD_SCISSOR_HPP
#define PARALLEL_RDP_LOAD_SCISSOR_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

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

// The last register slot of a PRRG payload, which no register uses: 1 when a
// renderer gave the registers. Cores up to 0.4.0 leave it 0, and so does a save
// made while no renderer runs and no load has given registers.
enum : size_t { RegistersGivenOffset = 1020 };

inline void mark_registers_given(uint8_t *payload, bool given)
{
	payload[RegistersGivenOffset] = given;
}

inline bool registers_given(const uint8_t *payload)
{
	return payload[RegistersGivenOffset] == 1;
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

	void power_on() { given = own_empty = false; }

	// A PRRG payload starts with the scissor (CommandProcessor::transfer_registers
	// order: XLO, YLO, XHI, YHI). Null: the load put the registers back to their
	// start values. A payload can hold those too: an older core's, saved after a
	// load that left the scissor empty, or one saved without a renderer. Only in a
	// renderer's own (registers_given) had the game set none yet, and the run goes
	// on as the saving one did. That holds for this load alone: a later state
	// without registers still gets a stand-in.
	void registers_loaded(const uint8_t *payload)
	{
		given = own_empty = false;
		if (!payload)
			return;
		const auto slot = [payload](unsigned index) {
			return (uint32_t(payload[4 * index]) | uint32_t(payload[4 * index + 1]) << 8) & 0xfff;
		};
		if (slot(0) | slot(1) | slot(2) | slot(3))
			give(0x2d000000u | slot(0) << 12 | slot(1), slot(2) << 12 | slot(3));
		else
			own_empty = registers_given(payload);
	}

	// Null when the renderer keeps what it has.
	const uint32_t *loaded(const ViPicture &vi)
	{
		const bool keep_empty = own_empty;
		own_empty = false;
		if (given || keep_empty)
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
	bool own_empty = false;
};

// The registers and texture loads (PRRG, PRTL) a load gave while no renderer
// ran: a save reports them, and the next renderer starts from them.
class WaitingRegisters
{
public:
	void load(const uint8_t *payload, size_t size, const uint8_t *loads, size_t loads_size)
	{
		clear();
		registers.assign(payload, payload + size);
		if (loads)
			texture_loads.assign(loads, loads + loads_size);
	}

	void clear()
	{
		registers.clear();
		texture_loads.clear();
	}

	void save(uint8_t *payload, size_t size) const { copy(registers, payload, size); }
	void save_loads(uint8_t *payload, size_t size) const { copy(texture_loads, payload, size); }

	// The stand-in the keeper gave for an empty scissor (ScissorKeeper::loaded).
	void set_scissor(const uint32_t *words)
	{
		if (!words || registers.empty())
			return;
		const uint32_t slots[4] = { words[0] >> 12 & 0xfff, words[0] & 0xfff, words[1] >> 12 & 0xfff, words[1] & 0xfff };
		for (unsigned i = 0; i < 16; i++)
			registers[i] = uint8_t(slots[i / 4] >> (8 * (i % 4)));
	}

	// The game drew without a renderer: these are no longer its registers.
	void commands_dropped()
	{
		if (!registers.empty())
			mark_registers_given(registers.data(), false);
	}

	const uint8_t *get() const { return registers.empty() ? nullptr : registers.data(); }
	const uint8_t *get_loads() const { return texture_loads.empty() ? nullptr : texture_loads.data(); }

private:
	static void copy(const std::vector<uint8_t> &from, uint8_t *to, size_t size)
	{
		if (from.empty())
			memset(to, 0, size);
		else
			memcpy(to, from.data(), size);
	}

	std::vector<uint8_t> registers, texture_loads;
};
}
}

#endif
