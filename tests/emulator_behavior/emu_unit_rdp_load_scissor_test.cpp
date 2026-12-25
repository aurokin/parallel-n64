// SPDX-License-Identifier: MIT
//
// The scissor a renderer gets when a savestate or a new renderer would leave
// it with the empty one it starts with, and the registers held while no
// renderer runs (rdp_load_scissor.hpp).
#undef NDEBUG
#include "rdp_load_scissor.hpp"
#include <cassert>
#include <cstring>

using namespace RDP::detail;

namespace
{
const uint32_t LINE = 0x6c << 16 | 0x2ec;
const ViPicture LOW = { 320, LINE, 0x25 << 16 | 0x1ff, 0x200, 0x400 };

bool is_scissor(const uint32_t *words, unsigned xlo, unsigned ylo, unsigned xhi, unsigned yhi)
{
	return words && words[0] == (0x2d000000u | xlo << 12 | ylo) && words[1] == (xhi << 12 | yhi);
}

void put(uint8_t *payload, unsigned slot, uint32_t value)
{
	for (unsigned i = 0; i < 4; i++)
		payload[4 * slot + i] = uint8_t(value >> (8 * i));
}
uint32_t get(const uint8_t *payload, unsigned slot)
{
	return payload[4 * slot] | payload[4 * slot + 1] << 8 | payload[4 * slot + 2] << 16 | uint32_t(payload[4 * slot + 3]) << 24;
}

constexpr size_t REGISTERS = 5120, LOADS = 1280;

// One run of the core, with these joined as rdp.cpp joins them. The renderer is
// its registers.
struct Session
{
	ScissorKeeper keeper;
	WaitingRegisters waiting;
	std::vector<uint8_t> renderer; // empty: none runs

	void send_scissor(const uint32_t *words)
	{
		if (!words || renderer.empty())
			return;
		put(renderer.data(), 0, words[0] >> 12 & 0xfff);
		put(renderer.data(), 1, words[0] & 0xfff);
		put(renderer.data(), 2, words[1] >> 12 & 0xfff);
		put(renderer.data(), 3, words[1] & 0xfff);
	}

	void start_renderer()
	{
		renderer.assign(REGISTERS, 0);
		send_scissor(keeper.for_new_renderer());
		if (waiting.get())
			renderer.assign(waiting.get(), waiting.get() + REGISTERS);
		waiting.clear();
	}

	std::vector<uint8_t> save() const
	{
		std::vector<uint8_t> payload(REGISTERS, 0xee);
		if (renderer.empty())
			waiting.save(payload.data(), payload.size());
		else
		{
			payload = renderer;
			mark_registers_given(payload.data(), true);
		}
		return payload;
	}

	void load(const std::vector<uint8_t> &payload)
	{
		keeper.registers_loaded(payload.data());
		if (renderer.empty())
			waiting.load(payload.data(), payload.size(), nullptr, 0);
		else
			renderer = payload;
		load_without_registers();
	}

	// A full-speed state of 0.4.0 or older, at full speed: the session's stay.
	void load_without_registers()
	{
		const uint32_t *stand_in = keeper.loaded(LOW);
		send_scissor(stand_in);
		waiting.set_scissor(stand_in);
	}
};

bool shows_low(const std::vector<uint8_t> &registers)
{
	return !get(registers.data(), 0) && !get(registers.data(), 1) && get(registers.data(), 2) == 320 * 4 &&
	       get(registers.data(), 3) == 240 * 4;
}

void without_a_renderer()
{
	// A state saved while none runs holds no registers and says so. The one that
	// loads it draws, with a renderer already there or started afterwards.
	const std::vector<uint8_t> none = Session().save();
	assert(none == std::vector<uint8_t>(REGISTERS, 0) && !registers_given(none.data()));
	Session with;
	with.start_renderer();
	with.load(none);
	assert(shows_low(with.renderer) && shows_low(with.save()) && registers_given(with.save().data()));

	// An older core's state with the empty scissor, loaded before the renderer
	// starts: saved before or after that, it has a scissor.
	std::vector<uint8_t> old(REGISTERS, 0);
	put(old.data(), 20, 0x1234);
	Session early;
	early.load(old);
	assert(shows_low(early.save()) && get(early.save().data(), 20) == 0x1234 && !registers_given(early.save().data()));
	early.start_renderer();
	assert(shows_low(early.renderer) && get(early.renderer.data(), 20) == 0x1234);
	Session next;
	next.load(early.save());
	next.start_renderer();
	assert(shows_low(next.renderer) && registers_given(early.save().data()));

	// A renderer's own state, saved before the game has set a scissor: still none,
	// also when it waits for a renderer, and saved again there.
	Session boot;
	boot.start_renderer();
	const std::vector<uint8_t> unset = boot.save();
	assert(registers_given(unset.data()));
	Session waits;
	waits.load(unset);
	assert(waits.save() == unset);
	// But not once the game has drawn without one: it may have set its own.
	Session drew = waits;
	drew.waiting.commands_dropped();
	assert(!registers_given(drew.save().data()));
	waits.start_renderer();
	assert(waits.save() == unset);

	// That empty scissor is right for its own load only (Run-Ahead loads one every
	// frame): an old state after it gets the stand-in, with a renderer or without.
	Session ahead;
	ahead.start_renderer();
	ahead.load(ahead.save());
	assert(!get(ahead.renderer.data(), 2));
	ahead.load(ahead.save());
	assert(!get(ahead.renderer.data(), 2));
	ahead.load_without_registers();
	assert(shows_low(ahead.renderer));
	Session held;
	held.load(unset);
	held.load_without_registers();
	assert(shows_low(held.save()));
	held.start_renderer();
	assert(shows_low(held.renderer));

	// The texture loads wait with the registers.
	std::vector<uint8_t> loads(LOADS, 0x33), out(LOADS, 0xee);
	WaitingRegisters waiting;
	waiting.commands_dropped();
	waiting.save_loads(out.data(), out.size());
	assert(!waiting.get() && !waiting.get_loads() && out == std::vector<uint8_t>(LOADS, 0));
	waiting.load(old.data(), old.size(), loads.data(), loads.size());
	waiting.save_loads(out.data(), out.size());
	assert(out == loads && waiting.get_loads());
	waiting.load(old.data(), old.size(), nullptr, 0);
	assert(waiting.get() && !waiting.get_loads());
	waiting.clear();
	assert(!waiting.get());
}
} // namespace

int main()
{
	const auto picture = [](uint32_t width, uint32_t h_start, uint32_t v_start, uint32_t x_scale, uint32_t y_scale) {
		return scissor_after_load(ViPicture{ width, h_start, v_start, x_scale, y_scale });
	};

	// 320x240, 288 PAL lines, and 640x480 interlaced in both its forms.
	assert(is_scissor(scissor_after_load(LOW).words, 0, 0, 320 * 4, 240 * 4));
	assert(is_scissor(picture(320, LINE, 0x2f << 16 | 0x26d, 0x200, 0x400).words, 0, 0, 320 * 4, 288 * 4));
	assert(is_scissor(picture(640, LINE, 0x23 << 16 | 0x1fd, 0x400, 0x800).words, 0, 0, 640 * 4, 480 * 4));
	assert(is_scissor(picture(1280, LINE, 0x23 << 16 | 0x1fd, 0x400, 0x400).words, 0, 0, 640 * 4, 480 * 4));
	// Nothing on the VI yet, and values out of range.
	assert(is_scissor(picture(0, 0, 0, 0, 0).words, 0, 0, 1023 * 4, 1023 * 4));
	assert(is_scissor(picture(320, LINE, 0x1ff << 16 | 0x25, 0x200, 0x400).words, 0, 0, 1023 * 4, 1023 * 4));
	assert(is_scissor(picture(0xfff, 0, 0x3ff, 0xfff, 0xfff).words, 0, 0, 1023 * 4, 1023 * 4));

	const uint32_t game[2] = { 0xed008010, 0x004e03a0 }, triangle[2] = { 0xc8000000, 0 };
	ScissorKeeper keeper;

	// A game that has set none: a new renderer gets nothing, a load a stand-in,
	// once.
	keeper.observe(triangle);
	assert(!keeper.for_new_renderer());
	assert(is_scissor(keeper.loaded(LOW), 0, 0, 320 * 4, 240 * 4));
	assert(!keeper.loaded(LOW));

	// The game's own: a load keeps it, a new renderer gets it, bit for bit.
	keeper.observe(game);
	keeper.observe(triangle);
	assert(!keeper.loaded(LOW));
	assert(keeper.for_new_renderer() && memcmp(keeper.for_new_renderer(), game, sizeof(game)) == 0);

	// The next game starts without.
	keeper.power_on();
	assert(!keeper.for_new_renderer());

	// A state with the registers brings its scissor; one that put them back to
	// their start values leaves the stand-in to do.
	uint8_t payload[1024] = {};
	put(payload, 0, 8);
	put(payload, 1, 16);
	put(payload, 2, 0x4e0);
	put(payload, 3, 0x3a0);
	keeper.registers_loaded(payload);
	assert(!keeper.loaded(LOW));
	assert(is_scissor(keeper.for_new_renderer(), 8, 16, 0x4e0, 0x3a0));
	uint8_t start_values[1024] = {};
	keeper.registers_loaded(start_values);
	assert(!keeper.for_new_renderer());
	assert(is_scissor(keeper.loaded(LOW), 0, 0, 320 * 4, 240 * 4));
	keeper.observe(game);
	keeper.registers_loaded(nullptr);
	assert(is_scissor(keeper.loaded(LOW), 0, 0, 320 * 4, 240 * 4));

	// A renderer's own registers are what the game had: none.
	mark_registers_given(start_values, true);
	mark_registers_given(payload, true);
	keeper.registers_loaded(start_values);
	assert(!keeper.loaded(LOW));
	keeper.registers_loaded(payload);
	assert(!keeper.loaded(LOW) && is_scissor(keeper.for_new_renderer(), 8, 16, 0x4e0, 0x3a0));
	without_a_renderer();
	return 0;
}
