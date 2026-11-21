// A DP command whose words arrive over two DPC_END writes waits in the ingest
// buffer between them. The "PRDC" savestate chunk carries it: saved after the
// first write and loaded into a fresh ingest, the second write must hand the
// renderer the same complete command, at the same buffer positions, as the run
// that never saved.
#include "mupen64plus-video-paraLLEl/rdp_command_ingest.hpp"

#undef NDEBUG
#include <assert.h>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace RDP::detail;

namespace
{
std::vector<std::vector<uint32_t>> received;

void enqueue(void *, unsigned num_words, const uint32_t *words)
{
	received.emplace_back(words, words + num_words);
}

struct Ingest
{
	std::vector<uint32_t> buffer = std::vector<uint32_t>(CommandIngestCapacity * 2, 0);
	CommandIngestState state;
	uint32_t current = 0x1000, end = 0x1000, status = 0;
	Ingest() { state.cmd_data = buffer.data(); }

	// One DPC_END write: the list continues from CURRENT to `new_end`.
	void write_end(const std::vector<uint8_t> &dram, uint32_t new_end)
	{
		CommandIngestHooks hooks = {};
		hooks.frontend_available = true;
		hooks.enqueue_command = enqueue;
		end = new_end;
		const uint32_t start = 0;
		process_command_ingest(state, dram.data(), nullptr, start, end, current, status, hooks);
	}
};

void put(std::vector<uint8_t> &dram, uint32_t offset, uint32_t value)
{
	std::memcpy(dram.data() + offset, &value, 4);
}

// At 0x1000: three one-doubleword commands (fill colour), then a shaded,
// textured, Z-buffered triangle (22 doublewords), then one more fill colour.
std::vector<uint8_t> display_list()
{
	std::vector<uint8_t> dram(0x10000, 0);
	uint32_t at = 0x1000;
	for (int i = 0; i < 3; i++, at += 8)
	{
		put(dram, at, 0x37u << 24);
		put(dram, at + 4, 0x11110000u + i);
	}
	for (int i = 0; i < 22; i++, at += 8)
	{
		put(dram, at, i == 0 ? (0x0Fu << 24) | 0x00800123u : 0xA0000000u + i);
		put(dram, at + 4, 0xB0000000u + i);
	}
	put(dram, at, 0x37u << 24);
	put(dram, at + 4, 0x22220000u);
	return dram;
}

const uint32_t FIRST_END = 0x1000 + 8 * (3 + 9);   // the triangle's first 9 doublewords
const uint32_t SECOND_END = 0x1000 + 8 * (3 + 22 + 1);
}

int main()
{
	const auto dram = display_list();

	// The run that never saves.
	received.clear();
	Ingest plain;
	plain.write_end(dram, FIRST_END);
	assert(received.size() == 3);
	assert(plain.state.cmd_cur == 3 && plain.state.cmd_ptr == 12);
	plain.write_end(dram, SECOND_END);
	const auto expected = received;
	assert(expected.size() == 5 && expected[3].size() == 44 && expected[3][0] == ((0x0Fu << 24) | 0x00800123u));

	// Save between the writes, load into a fresh ingest, deliver the rest.
	received.clear();
	Ingest saving;
	saving.write_end(dram, FIRST_END);
	uint8_t payload[CommandIngestSavestateSize];
	assert(encode_command_ingest(saving.state, payload));
	Ingest loaded;
	loaded.current = saving.current;
	assert(decode_command_ingest(loaded.state, payload));
	assert(loaded.state.cmd_cur == 3 && loaded.state.cmd_ptr == 12);
	auto before = received;
	received.clear();
	loaded.write_end(dram, SECOND_END);
	before.insert(before.end(), received.begin(), received.end());
	assert(before == expected);

	// A fresh ingest without the chunk loses the first half: the renderer gets
	// a misread stream instead of the triangle.
	received.clear();
	Ingest fresh;
	fresh.current = saving.current;
	fresh.write_end(dram, SECOND_END);
	for (const auto &command : received)
		assert(command != expected[3]);

	// Nothing pending encodes as positions 0, 0 (the ingest resets them when it
	// has consumed everything) and restores to an empty ingest.
	{
		Ingest idle;
		idle.write_end(dram, 0x1000 + 8 * 3);
		assert(idle.state.cmd_cur == 0 && idle.state.cmd_ptr == 0);
		assert(encode_command_ingest(idle.state, payload));
		Ingest back;
		back.state.cmd_cur = 5;
		back.state.cmd_ptr = 7;
		assert(decode_command_ingest(back.state, payload));
		assert(back.state.cmd_cur == 0 && back.state.cmd_ptr == 0);
	}

	// The bound: more pending words than the longest command leaves are not
	// described (the save fails), and such a payload does not load.
	{
		Ingest bad;
		bad.state.cmd_cur = 0;
		bad.state.cmd_ptr = int(CommandIngestMaxPending + 1);
		assert(!encode_command_ingest(bad.state, payload));
		uint8_t wide[CommandIngestSavestateSize] = {};
		put_ingest_word(wide + 0, 10);
		put_ingest_word(wide + 4, 10 + CommandIngestMaxPending + 1);
		Ingest back;
		back.state.cmd_cur = 1;
		back.state.cmd_ptr = 2;
		assert(!decode_command_ingest(back.state, wide));
		assert(back.state.cmd_cur == 0 && back.state.cmd_ptr == 0);
	}
	return 0;
}
