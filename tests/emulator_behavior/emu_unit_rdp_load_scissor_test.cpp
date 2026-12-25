// SPDX-License-Identifier: MIT
//
// The scissor a renderer gets when a savestate or a new renderer would leave
// it with the empty one it starts with (rdp_load_scissor.hpp).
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
	uint8_t payload[64] = {};
	put(payload, 0, 8);
	put(payload, 1, 16);
	put(payload, 2, 0x4e0);
	put(payload, 3, 0x3a0);
	keeper.registers_loaded(payload, false);
	assert(!keeper.loaded(LOW));
	assert(is_scissor(keeper.for_new_renderer(), 8, 16, 0x4e0, 0x3a0));
	const uint8_t start_values[64] = {};
	keeper.registers_loaded(start_values, false);
	assert(!keeper.for_new_renderer());
	assert(is_scissor(keeper.loaded(LOW), 0, 0, 320 * 4, 240 * 4));
	keeper.observe(game);
	keeper.registers_loaded(nullptr, false);
	assert(is_scissor(keeper.loaded(LOW), 0, 0, 320 * 4, 240 * 4));

	// A core that saves with the texture loads saved what the game had: none.
	keeper.registers_loaded(start_values, true);
	assert(!keeper.loaded(LOW));
	keeper.registers_loaded(payload, true);
	assert(!keeper.loaded(LOW) && is_scissor(keeper.for_new_renderer(), 8, 16, 0x4e0, 0x3a0));
	return 0;
}
