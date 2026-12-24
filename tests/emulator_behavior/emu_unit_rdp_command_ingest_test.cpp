#include "mupen64plus-video-paraLLEl/rdp_command_ingest.hpp"
#include "mupen64plus-video-paraLLEl/z64.h"
#include "support/emu_seed.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

using namespace RDP::detail;

namespace
{
struct CallbackHarness
{
	unsigned enqueue_calls = 0;
	unsigned interrupt_calls = 0;
	unsigned signal_calls = 0;
	unsigned wait_calls = 0;
	unsigned last_num_words = 0;
	uint64_t signal_value = 0x1234u;
	uint64_t waited_timeline = 0;
	bool wait_timeline_matches_signal = false;
	std::vector<uint32_t> last_words;
	std::vector<int> order;
};

static void check(bool condition, const char *message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << std::endl;
		std::exit(1);
	}
}

static void write_u32(uint8_t *base, uint32_t offset, uint32_t value)
{
	std::memcpy(base + offset, &value, sizeof(value));
}

static void cb_enqueue(void *userdata, unsigned num_words, const uint32_t *words)
{
	auto *h = static_cast<CallbackHarness *>(userdata);
	h->enqueue_calls++;
	h->last_num_words = num_words;
	h->last_words.assign(words, words + num_words);
}

static uint64_t cb_signal(void *userdata)
{
	auto *h = static_cast<CallbackHarness *>(userdata);
	h->signal_calls++;
	h->order.push_back(1);
	return h->signal_value;
}

static void cb_wait(void *userdata, uint64_t timeline)
{
	auto *h = static_cast<CallbackHarness *>(userdata);
	h->wait_calls++;
	h->order.push_back(2);
	h->waited_timeline = timeline;
	h->wait_timeline_matches_signal = (timeline == h->signal_value);
}

static void cb_interrupt(void *userdata)
{
	auto *h = static_cast<CallbackHarness *>(userdata);
	h->interrupt_calls++;
	h->order.push_back(3);
}

static CommandIngestHooks make_hooks(CallbackHarness &h, bool frontend)
{
	CommandIngestHooks hooks = {};
	hooks.frontend_available = frontend;
	hooks.userdata = &h;
	hooks.enqueue_command = &cb_enqueue;
	hooks.signal_timeline = &cb_signal;
	hooks.wait_for_timeline = &cb_wait;
	hooks.raise_dp_interrupt = &cb_interrupt;
	return hooks;
}

static void test_dram_path_alignment_and_enqueue()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x08000000u); // opcode 8, length 4.
	write_u32(dram, 0x04, 0x11111111u);
	write_u32(dram, 0x08, 0x22222222u);
	write_u32(dram, 0x0c, 0x33333333u);
	write_u32(dram, 0x10, 0x44444444u);
	write_u32(dram, 0x14, 0x55555555u);
	write_u32(dram, 0x18, 0x66666666u);
	write_u32(dram, 0x1c, 0x77777777u);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0x111u;
	uint32_t dpc_end = 0x25u;
	uint32_t dpc_current = 0x5u;
	uint32_t dpc_status = DP_STATUS_FREEZE;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check((dpc_status & DP_STATUS_FREEZE) != 0, "DP_STATUS_FREEZE belongs to the core and must stay set");
	check(h.enqueue_calls == 1, "expected one enqueue call for opcode 8");
	check(h.last_num_words == 8, "unexpected enqueue word count");
	check(h.last_words.size() == 8, "unexpected payload length");
	check(h.last_words[0] == 0x08000000u, "unexpected payload word 0");
	check(h.last_words[1] == 0x11111111u, "unexpected payload word 1");
	check(h.interrupt_calls == 0, "unexpected interrupt call");
	check(state.cmd_cur == 0 && state.cmd_ptr == 0, "state should reset after complete parse");
	check(dpc_current == dpc_end, "DPC current should move to end");
}

// The address registers reach 16 MB, RDRAM ends at 8: a list that runs past the
// end reads zeroes there, not what lies behind the emulated memory.
static void test_list_past_the_end_of_rdram()
{
	constexpr uint32_t Rdram = 8 * 1024 * 1024;
	std::vector<uint8_t> memory(Rdram + 0x100, 0);
	std::vector<uint8_t> dmem(0x1000, 0);
	write_u32(memory.data(), Rdram - 8, 0x37000000u); // SetFillColor, the last words of RDRAM.
	for (uint32_t at = 0; at < 0x100; at += 8)
		write_u32(memory.data(), Rdram + at, 0x29000000u); // Beyond them: SyncFull.

	for (const uint32_t begin : { Rdram - 8, Rdram })
	{
		std::array<uint32_t, 64> cmd_data = {};
		CommandIngestState state = {};
		state.cmd_data = cmd_data.data();
		uint32_t dpc_start = begin, dpc_end = Rdram + 0x40, dpc_current = begin, dpc_status = 0;
		CallbackHarness h = {};
		CommandIngestHooks hooks = make_hooks(h, true);

		process_command_ingest(state, memory.data(), dmem.data(), dpc_start, dpc_end, dpc_current, dpc_status, hooks);

		check(h.enqueue_calls == (begin < Rdram ? 1u : 0u), "only the command inside RDRAM reaches the renderer");
		check(h.interrupt_calls == 0, "a word behind RDRAM was taken for a SyncFull");
		check(dpc_current == dpc_end && state.cmd_ptr == 0, "the whole list is consumed");
	}
}

static void test_xbus_path_alignment_and_syncfull_interrupt()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dmem, 0x00, 0x07000000u); // ignored if alignment works.
	write_u32(dmem, 0x04, 0xaaaaaaaau);
	write_u32(dmem, 0x08, 0x29000000u); // SyncFull at aligned offset 8.
	write_u32(dmem, 0x0c, 0xbbbbbbbbu);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0;
	uint32_t dpc_end = 0x11u;
	uint32_t dpc_current = 0x9u;
	uint32_t dpc_status = DP_STATUS_FREEZE | DP_STATUS_XBUS_DMA;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, false);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 0, "frontend disabled should skip enqueue");
	check(h.interrupt_calls == 1, "SyncFull should raise one interrupt");
	check(h.signal_calls == 0 && h.wait_calls == 0, "frontend-disabled SyncFull should not signal/wait");
	check(dpc_current == dpc_end, "DPC current should move to end");
}

// Hardware leaves DPC_START at the last latched START when a list ends; only
// CURRENT follows END (n64-systemtest rdp "RDP STATUS: Flags during a run";
// krom RDPTest CPU/RSP expect START = list start, CURRENT = END).
static void test_list_leaves_dpc_start()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x1000, 0x27000000u); // SyncPipe
	write_u32(dram, 0x1008, 0x29000000u); // SyncFull

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0x1000u;
	uint32_t dpc_current = 0x1000u;
	uint32_t dpc_end = 0x1010u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, false);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.interrupt_calls == 1, "list should reach SyncFull");
	check(dpc_current == 0x1010u, "DPC current should move to end");
	check(dpc_start == 0x1000u, "a list must leave DPC start alone");
}

static void test_xbus_long_command_length_decode()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x2000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	// Opcode 0x0f should decode as 22 qwords (44 words).
	const uint32_t xbus_base = 0x8u; // dpc_current misalignment is masked down to this base.
	for (unsigned i = 0; i < 22; i++)
	{
		const uint32_t w0 = (i == 0) ? 0x0f000000u : (0x0f000000u | i);
		const uint32_t w1 = 0xabc00000u | i;
		write_u32(dmem, xbus_base + i * sizeof(uint64_t), w0);
		write_u32(dmem, xbus_base + i * sizeof(uint64_t) + 4u, w1);
	}

	std::array<uint32_t, 128> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0x9u;
	uint32_t dpc_current = 0x9u;
	uint32_t dpc_end = 0xb9u; // masked to 0xb8 => 22 qwords.
	uint32_t dpc_status = DP_STATUS_XBUS_DMA;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 1, "xbus long command should enqueue once");
	check(h.last_num_words == 44u, "xbus long command expected 44-word payload");
	check(h.last_words.size() == 44u, "xbus long command payload size mismatch");
	check(h.last_words[0] == 0x0f000000u, "xbus long command payload head mismatch");
	check(h.interrupt_calls == 0, "xbus long non-SyncFull command should not interrupt");
	check(state.cmd_cur == 0 && state.cmd_ptr == 0, "xbus long command parser state should reset");
	check(dpc_current == dpc_end, "xbus long command DPC reset mismatch");
}

static void test_command_buffer_overflow_guard()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x29000000u);
	write_u32(dram, 0x04, 0);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();
	state.cmd_ptr = (0x0003FFFF >> 3);

	uint32_t dpc_start = 0x10u;
	uint32_t dpc_end = 0x08u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = DP_STATUS_FREEZE;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 0, "overflow guard should bypass enqueue");
	check(h.interrupt_calls == 0, "overflow guard should bypass interrupt");
	check(state.cmd_ptr == int(0x0003FFFF >> 3), "overflow guard should keep cmd_ptr unchanged");
	check(state.cmd_cur == 0, "overflow guard should keep cmd_cur unchanged");
	check(dpc_start == 0x10u && dpc_current == 0x00u, "overflow guard should not reset DPC regs");
	check((dpc_status & DP_STATUS_FREEZE) != 0, "overflow guard must not touch DP_STATUS_FREEZE");
}

static void test_incomplete_command_tail_behavior()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x08000000u); // opcode 8 requires 4 qwords, but we only provide 1.
	write_u32(dram, 0x04, 0x11111111u);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0x500u;
	uint32_t dpc_end = 0x08u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 0, "incomplete tail should not enqueue");
	check(h.interrupt_calls == 0, "incomplete tail should not interrupt");
	check(state.cmd_ptr == 1 && state.cmd_cur == 0, "incomplete tail should keep parser state pending");
	check(dpc_current == dpc_end, "incomplete tail should move DPC current to end");
}

static void test_incomplete_tail_with_complete_prefix()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	// Complete command 0 (opcode 8, 4 qwords).
	write_u32(dram, 0x00, 0x08000000u);
	write_u32(dram, 0x04, 0x11111111u);
	write_u32(dram, 0x08, 0x22222222u);
	write_u32(dram, 0x0c, 0x33333333u);
	write_u32(dram, 0x10, 0x44444444u);
	write_u32(dram, 0x14, 0x55555555u);
	write_u32(dram, 0x18, 0x66666666u);
	write_u32(dram, 0x1c, 0x77777777u);

	// Incomplete command 1 (opcode 8 requires 4 qwords, only 2 provided).
	write_u32(dram, 0x20, 0x08000000u);
	write_u32(dram, 0x24, 0xaaaaaaaau);
	write_u32(dram, 0x28, 0xbbbbbbbbu);
	write_u32(dram, 0x2c, 0xccccccccu);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0x00u;
	uint32_t dpc_end = 0x30u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 1, "complete prefix command should enqueue before incomplete tail");
	check(h.last_num_words == 8, "unexpected command length for complete prefix command");
	check(state.cmd_cur == 4 && state.cmd_ptr == 6,
	      "parser should retain pending qwords for incomplete tail command");
	check(dpc_current == dpc_end, "incomplete tail should still move DPC current to end");
}

static void test_incomplete_command_resume_across_calls()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x08000000u);
	write_u32(dram, 0x04, 0x11111111u);
	write_u32(dram, 0x08, 0x22222222u);
	write_u32(dram, 0x0c, 0x33333333u);
	write_u32(dram, 0x10, 0x44444444u);
	write_u32(dram, 0x14, 0x55555555u);
	write_u32(dram, 0x18, 0x66666666u);
	write_u32(dram, 0x1c, 0x77777777u);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0x00u;
	uint32_t dpc_end = 0x08u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	// First call: incomplete command chunk.
	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);
	check(h.enqueue_calls == 0, "first call should not enqueue incomplete command");
	check(state.cmd_cur == 0 && state.cmd_ptr == 1, "first call should preserve one pending qword");

	// Second call: provide remaining qwords.
	dpc_end = 0x20u;
	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 1, "second call should complete and enqueue pending command");
	check(h.last_num_words == 8, "unexpected resumed command word count");
	check(h.last_words.size() == 8, "unexpected resumed payload size");
	check(h.last_words[0] == 0x08000000u && h.last_words[1] == 0x11111111u,
	      "resumed command payload mismatch at head");
	check(state.cmd_cur == 0 && state.cmd_ptr == 0, "state should reset after resumed command is consumed");
	check(dpc_current == dpc_end, "DPC current should move to end after resumed parse");
}

static void test_syncfull_synchronous_ordering()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x29000000u);
	write_u32(dram, 0x04, 0xfeedfaceu);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0;
	uint32_t dpc_end = 0x08u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 1, "SyncFull should enqueue when frontend is present");
	check(h.signal_calls == 1, "synchronous SyncFull should signal once");
	check(h.wait_calls == 1, "synchronous SyncFull should wait once");
	check(h.wait_timeline_matches_signal, "wait should use signaled timeline value");
	check(h.interrupt_calls == 1, "SyncFull should raise interrupt");
	check(h.order.size() == 3, "unexpected callback ordering length");
	check(h.order[0] == 1 && h.order[1] == 2 && h.order[2] == 3,
	      "expected callback ordering signal->wait->interrupt");
}

static void test_repeated_syncfull_synchronous_ordering()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x29000000u);
	write_u32(dram, 0x04, 0xaaaabbbb);
	write_u32(dram, 0x08, 0x29000000u);
	write_u32(dram, 0x0c, 0xccccdddd);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0;
	uint32_t dpc_end = 0x10u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 2, "both SyncFull commands should enqueue");
	check(h.signal_calls == 2, "expected one signal per SyncFull");
	check(h.wait_calls == 2, "expected one wait per SyncFull");
	check(h.interrupt_calls == 2, "expected one interrupt per SyncFull");
	check(h.order.size() == 6, "unexpected callback order count for repeated SyncFull");
	check(h.order[0] == 1 && h.order[1] == 2 && h.order[2] == 3 &&
	              h.order[3] == 1 && h.order[4] == 2 && h.order[5] == 3,
	      "expected repeated signal->wait->interrupt ordering");
}

static void test_syncfull_without_frontend_still_interrupts()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x29000000u);
	write_u32(dram, 0x04, 0x13579bdfu);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0;
	uint32_t dpc_end = 0x08u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, false);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 0, "frontend-disabled SyncFull should not enqueue");
	check(h.signal_calls == 0, "frontend-disabled SyncFull should not signal");
	check(h.wait_calls == 0, "frontend-disabled SyncFull should not wait");
	check(h.interrupt_calls == 1, "frontend-disabled SyncFull should still interrupt");
}

static void test_syncfull_with_missing_timeline_callbacks_still_interrupts()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x29000000u);
	write_u32(dram, 0x04, 0x2468ace0u);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0;
	uint32_t dpc_end = 0x08u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);
	hooks.signal_timeline = nullptr;
	hooks.wait_for_timeline = nullptr;

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 1, "frontend-enabled SyncFull should still enqueue");
	check(h.signal_calls == 0, "missing signal callback should skip signaling");
	check(h.wait_calls == 0, "missing wait callback should skip waiting");
	check(h.interrupt_calls == 1, "SyncFull should still interrupt with missing timeline callbacks");
	check(h.order.size() == 1 && h.order[0] == 3, "interrupt should still be observed in callback ordering");
}

static void test_commands_below_8_do_not_enqueue()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x07000000u);
	write_u32(dram, 0x04, 0x12345678u);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0;
	uint32_t dpc_end = 0x08u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 0, "opcode < 8 should not enqueue");
	check(h.interrupt_calls == 0, "opcode < 8 should not interrupt");
}

static void test_opcode_boundary_low_and_high()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x00000000u); // opcode 0, length 1, no enqueue.
	write_u32(dram, 0x04, 0x11111111u);
	write_u32(dram, 0x08, 0x3f000000u); // opcode 63, length 1, enqueue.
	write_u32(dram, 0x0c, 0x22222222u);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0;
	uint32_t dpc_end = 0x10u;
	uint32_t dpc_current = 0x00u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, true);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.enqueue_calls == 1, "only opcode >= 8 boundary command should enqueue");
	check(h.last_num_words == 2, "opcode 63 should decode as length-1 command");
	check(h.last_words.size() == 2 && h.last_words[0] == 0x3f000000u,
	      "opcode 63 payload mismatch");
	check(h.interrupt_calls == 0, "non-SyncFull boundary commands should not interrupt");
}

static void test_high_address_bits_are_masked_before_dram_guard()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x00, 0x29000000u);
	write_u32(dram, 0x04, 0xdecafbad);

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	uint32_t dpc_start = 0;
	uint32_t dpc_end = 0x81000008u;
	uint32_t dpc_current = 0x81000000u;
	uint32_t dpc_status = 0;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, false);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

	check(h.interrupt_calls == 1, "high address bits should be masked, allowing command decode");
	check(dpc_current == dpc_end, "DPC current should move to end");
}

static void test_deterministic_fuzz_stream_bounds()
{
	constexpr unsigned max_qwords = 32;

	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	std::array<uint32_t, max_qwords * 2> cmd_data = {};
	uint32_t rng = EmuTest::resolve_seed("EMU_FUZZ_SEED", 0x1a2b3c4du,
	                                     "emu.unit.rdp_command_ingest", "fuzz_seed");

	for (unsigned iter = 0; iter < 256; iter++)
	{
		CommandIngestState state = {};
		state.cmd_data = cmd_data.data();

		const unsigned qwords = (EmuTest::next_xorshift32(rng) % max_qwords) + 1;
		for (unsigned i = 0; i < qwords * 2; i++)
		{
			const uint32_t value = EmuTest::next_xorshift32(rng);
			write_u32(dram, i * sizeof(uint32_t), value);
			write_u32(dmem, i * sizeof(uint32_t), value);
		}

		uint32_t dpc_start = 0;
		uint32_t dpc_current = 0;
		uint32_t dpc_end = qwords * sizeof(uint64_t);
		uint32_t dpc_status = (EmuTest::next_xorshift32(rng) & 1u) ? DP_STATUS_XBUS_DMA : 0u;
		dpc_status |= DP_STATUS_FREEZE;

		CallbackHarness h = {};
		CommandIngestHooks hooks = make_hooks(h, false);
		process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

		check((dpc_status & DP_STATUS_FREEZE) != 0, "fuzz: freeze bit must never be cleared");
		check(state.cmd_cur >= 0 && state.cmd_ptr >= 0, "fuzz: parser indices must remain non-negative");
		check(state.cmd_cur <= state.cmd_ptr, "fuzz: cmd_cur must not exceed cmd_ptr");
		check(state.cmd_ptr <= int(max_qwords), "fuzz: cmd_ptr should remain within copied qword range");
	}
}

// Each END write sets PIPE_BUSY and START_GCLK, which only SyncFull clears,
// and leaves CBUF_READY set (n64-systemtest rdp "RDP STATUS: Flags during a
// run" waits for exactly these values; krom RDPTestCPU expects 0x80 after a
// list ending in SyncFull).
static void test_status_flags_follow_syncfull()
{
	std::vector<uint32_t> dram_words(0x2000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	write_u32(dram, 0x1000, 0x27000000u); // SyncPipe
	write_u32(dram, 0x1008, 0x29000000u); // SyncFull

	std::array<uint32_t, 64> cmd_data = {};
	CommandIngestState state = {};
	state.cmd_data = cmd_data.data();

	const uint32_t running = DP_STATUS_CBUF_READY | DP_STATUS_PIPE_BUSY | DP_STATUS_START_GCLK;
	uint32_t dpc_start = 0x1000u;
	uint32_t dpc_current = 0x1000u;
	uint32_t dpc_end = 0x1000u;
	uint32_t dpc_status = DP_STATUS_START_GCLK;
	CallbackHarness h = {};
	CommandIngestHooks hooks = make_hooks(h, false);

	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);
	check(dpc_status == running, "an empty list still starts the engine");

	dpc_end = 0x1008u;
	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);
	check(dpc_status == running, "commands before SyncFull keep the pipe busy");

	dpc_end = 0x1010u;
	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);
	check(dpc_status == DP_STATUS_CBUF_READY, "SyncFull idles the pipe and stops the clock");

	dpc_status |= DP_STATUS_XBUS_DMA | DP_STATUS_FREEZE;
	process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);
	check((dpc_status & (DP_STATUS_XBUS_DMA | DP_STATUS_FREEZE)) == (DP_STATUS_XBUS_DMA | DP_STATUS_FREEZE),
	      "the engine bits leave the core-owned bits alone");
}

static void test_full_opcode_length_lut_matrix()
{
	static const unsigned expected_lengths[64] = {
		1, 1, 1, 1, 1, 1, 1, 1, 4, 6, 12, 14, 12, 14, 20, 22,
		1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,
		1, 1, 1, 1, 2, 2, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,
		1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,
	};

	std::vector<uint32_t> dram_words(0x4000 / 4, 0);
	std::vector<uint32_t> dmem_words(0x1000 / 4, 0);
	uint8_t *dram = reinterpret_cast<uint8_t *>(dram_words.data());
	uint8_t *dmem = reinterpret_cast<uint8_t *>(dmem_words.data());

	for (uint32_t opcode = 0; opcode < 64; opcode++)
	{
		std::fill(dram_words.begin(), dram_words.end(), 0u);
		std::fill(dmem_words.begin(), dmem_words.end(), 0u);

		const unsigned qwords = expected_lengths[opcode];
		for (unsigned i = 0; i < qwords; i++)
		{
			const uint32_t w0 = (i == 0) ? (opcode << 24) : (0x10000000u | (opcode << 8) | i);
			const uint32_t w1 = 0xa0000000u | (opcode << 8) | i;
			write_u32(dram, i * sizeof(uint64_t), w0);
			write_u32(dram, i * sizeof(uint64_t) + 4u, w1);
		}

		std::array<uint32_t, 128> cmd_data = {};
		CommandIngestState state = {};
		state.cmd_data = cmd_data.data();

		uint32_t dpc_start = 0;
		uint32_t dpc_current = 0;
		uint32_t dpc_end = qwords * sizeof(uint64_t);
		uint32_t dpc_status = 0;

		CallbackHarness h = {};
		CommandIngestHooks hooks = make_hooks(h, true);
		process_command_ingest(state, dram, dmem, dpc_start, dpc_end, dpc_current, dpc_status, hooks);

		const bool should_enqueue = opcode >= 8;
		check(h.enqueue_calls == (should_enqueue ? 1u : 0u), "opcode LUT matrix enqueue mismatch");
		if (should_enqueue)
		{
			check(h.last_num_words == qwords * 2u, "opcode LUT matrix enqueue length mismatch");
			check(h.last_words.size() == qwords * 2u, "opcode LUT matrix payload size mismatch");
			check((h.last_words[0] >> 24) == opcode, "opcode LUT matrix payload opcode mismatch");
		}

		const unsigned expected_interrupts = (opcode == 0x29u) ? 1u : 0u;
		check(h.interrupt_calls == expected_interrupts, "opcode LUT matrix interrupt mismatch");
		check(h.signal_calls == expected_interrupts && h.wait_calls == expected_interrupts,
		      "opcode LUT matrix should wait only on SyncFull");
		check(state.cmd_cur == 0 && state.cmd_ptr == 0, "opcode LUT matrix parser state should reset");
		check(dpc_current == dpc_end, "opcode LUT matrix DPC reset mismatch");
	}
}
}

int main()
{
	test_dram_path_alignment_and_enqueue();
	test_list_leaves_dpc_start();
	test_list_past_the_end_of_rdram();
	test_xbus_path_alignment_and_syncfull_interrupt();
	test_xbus_long_command_length_decode();
	test_command_buffer_overflow_guard();
	test_incomplete_command_tail_behavior();
	test_incomplete_tail_with_complete_prefix();
	test_incomplete_command_resume_across_calls();
	test_syncfull_synchronous_ordering();
	test_repeated_syncfull_synchronous_ordering();
	test_syncfull_without_frontend_still_interrupts();
	test_syncfull_with_missing_timeline_callbacks_still_interrupts();
	test_commands_below_8_do_not_enqueue();
	test_opcode_boundary_low_and_high();
	test_high_address_bits_are_masked_before_dram_guard();
	test_deterministic_fuzz_stream_bounds();
	test_full_opcode_length_lut_matrix();
	test_status_flags_follow_syncfull();
	std::cout << "emu_unit_rdp_command_ingest_test: PASS" << std::endl;
	return 0;
}
