#ifndef PARALLEL_RDP_COMMAND_INGEST_HPP
#define PARALLEL_RDP_COMMAND_INGEST_HPP

#include "z64.h"
#include <cstdint>

namespace RDP
{
namespace detail
{
struct CommandIngestState
{
	int cmd_cur = 0;
	int cmd_ptr = 0;
	uint32_t *cmd_data = nullptr;
};

struct CommandIngestHooks
{
	bool frontend_available = false;
	void *userdata = nullptr;

	// Every complete command, with or without a renderer: what the machine
	// sees of the list must not depend on one.
	void (*observe_command)(void *userdata, const uint32_t *words) = nullptr;
	void (*enqueue_command)(void *userdata, unsigned num_words, const uint32_t *words) = nullptr;
	uint64_t (*signal_timeline)(void *userdata) = nullptr;
	void (*wait_for_timeline)(void *userdata, uint64_t timeline) = nullptr;
	void (*raise_dp_interrupt)(void *userdata) = nullptr;
};

// The bytes behind the `dram` pointer: all the RDRAM a console can have.
constexpr uint32_t CommandIngestRdramSize = 8 * 1024 * 1024;

// Consumes the commands between DPC_CURRENT and DPC_END. A list moves only
// CURRENT (to END); DPC_START keeps the address last latched by a START write,
// so it is taken read-only.
inline void process_command_ingest(CommandIngestState &state,
                                   const uint8_t *dram,
                                   const uint8_t *sp_dmem,
                                   const uint32_t & /* dpc_start_reg */,
                                   uint32_t &dpc_end_reg,
                                   uint32_t &dpc_current_reg,
                                   uint32_t &dpc_status_reg,
                                   const CommandIngestHooks &hooks)
{
	static const unsigned cmd_len_lut[64] = {
		1, 1, 1, 1, 1, 1, 1, 1, 4, 6, 12, 14, 12, 14, 20, 22,
		1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,
		1, 1, 1, 1, 2, 2, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,
		1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,
	};

	// Every END write starts the command engine, even with nothing to read:
	// the pipe reads busy and the clock runs until a SyncFull, and the buffer
	// reports ready once the commands are taken (as is always the case here,
	// since they are consumed inside the write).
	dpc_status_reg |= DP_STATUS_PIPE_BUSY | DP_STATUS_START_GCLK | DP_STATUS_CBUF_READY;

	const uint32_t DP_CURRENT = dpc_current_reg & 0x00FFFFF8;
	const uint32_t DP_END = dpc_end_reg & 0x00FFFFF8;

	int length = DP_END - DP_CURRENT;
	if (length <= 0)
		return;

	length = unsigned(length) >> 3;
	if ((state.cmd_ptr + length) & ~(0x0003FFFF >> 3))
		return;

	uint32_t offset = DP_CURRENT;
	if (dpc_status_reg & DP_STATUS_XBUS_DMA)
	{
		do
		{
			offset &= 0xFF8;
			state.cmd_data[2 * state.cmd_ptr + 0] = *reinterpret_cast<const uint32_t *>(sp_dmem + offset);
			state.cmd_data[2 * state.cmd_ptr + 1] = *reinterpret_cast<const uint32_t *>(sp_dmem + offset + 4);
			offset += sizeof(uint64_t);
			state.cmd_ptr++;
		} while (--length > 0);
	}
	else
	{
		// The address registers reach 16 MB and RDRAM ends at 8: past it there
		// is no memory, and the words read as zero.
		const uint32_t backed_end = DP_END < CommandIngestRdramSize ? DP_END : CommandIngestRdramSize;
		for (; offset < backed_end; offset += sizeof(uint64_t), state.cmd_ptr++)
		{
			state.cmd_data[2 * state.cmd_ptr + 0] = *reinterpret_cast<const uint32_t *>(dram + offset);
			state.cmd_data[2 * state.cmd_ptr + 1] = *reinterpret_cast<const uint32_t *>(dram + offset + 4);
		}
		for (; offset < DP_END; offset += sizeof(uint64_t), state.cmd_ptr++)
			state.cmd_data[2 * state.cmd_ptr + 0] = state.cmd_data[2 * state.cmd_ptr + 1] = 0;
	}

	while (state.cmd_cur - state.cmd_ptr < 0)
	{
		uint32_t w1 = state.cmd_data[2 * state.cmd_cur];
		uint32_t command = (w1 >> 24) & 63;
		int cmd_length = cmd_len_lut[command];

		if (state.cmd_ptr - state.cmd_cur - cmd_length < 0)
		{
			dpc_current_reg = dpc_end_reg;
			return;
		}

		if (hooks.observe_command)
			hooks.observe_command(hooks.userdata, &state.cmd_data[2 * state.cmd_cur]);
		if (command >= 8 && hooks.frontend_available && hooks.enqueue_command)
			hooks.enqueue_command(hooks.userdata, cmd_length * 2, &state.cmd_data[2 * state.cmd_cur]);

		// SyncFull (opcode 0x29). The wait hook finishes the submitted work
		// before the DP interrupt, so RDRAM holds its output when the CPU sees
		// the interrupt.
		if (command == 0x29)
		{
			dpc_status_reg &= ~(DP_STATUS_PIPE_BUSY | DP_STATUS_CMD_BUSY | DP_STATUS_START_GCLK);
			if (hooks.frontend_available && hooks.signal_timeline && hooks.wait_for_timeline)
				hooks.wait_for_timeline(hooks.userdata, hooks.signal_timeline(hooks.userdata));
			if (hooks.raise_dp_interrupt)
				hooks.raise_dp_interrupt(hooks.userdata);
		}

		state.cmd_cur += cmd_length;
	}

	state.cmd_ptr = 0;
	state.cmd_cur = 0;
	dpc_current_reg = dpc_end_reg;
}

// Capacity of the ingest buffer in doublewords; a list that would run past it
// is dropped (the check at the top of process_command_ingest).
constexpr unsigned CommandIngestCapacity = 0x00040000 >> 3;
// After a call, only a command whose words have not all arrived is left
// (cmd_cur..cmd_ptr): every complete one is consumed, and the longest command
// (a shaded, textured, Z-buffered triangle) is 22 doublewords.
constexpr unsigned CommandIngestMaxPending = 21;

// Savestate payload ("PRDC", docs/SAVESTATE_FORMAT.md), little-endian:
// cmd_cur, cmd_ptr (doubleword positions; the overflow check depends on
// where in the buffer the pending words sit), then the pending doublewords as
// they were read, zero-padded to CommandIngestMaxPending.
constexpr size_t CommandIngestSavestateSize = 8 + 8 * CommandIngestMaxPending;

inline void put_ingest_word(uint8_t *p, uint32_t v)
{
	p[0] = uint8_t(v);
	p[1] = uint8_t(v >> 8);
	p[2] = uint8_t(v >> 16);
	p[3] = uint8_t(v >> 24);
}

inline uint32_t get_ingest_word(const uint8_t *p)
{
	return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// Returns false for a state that does not satisfy the bounds above (which the
// ingest never leaves); the save then fails rather than store it.
inline bool encode_command_ingest(const CommandIngestState &state, uint8_t *out)
{
	if (state.cmd_cur < 0 || state.cmd_ptr < state.cmd_cur ||
	    unsigned(state.cmd_ptr - state.cmd_cur) > CommandIngestMaxPending ||
	    unsigned(state.cmd_ptr) > CommandIngestCapacity)
		return false;
	for (size_t i = 0; i < CommandIngestSavestateSize; i++)
		out[i] = 0;
	put_ingest_word(out + 0, uint32_t(state.cmd_cur));
	put_ingest_word(out + 4, uint32_t(state.cmd_ptr));
	for (int i = 0; i < 2 * (state.cmd_ptr - state.cmd_cur); i++)
		put_ingest_word(out + 8 + 4 * i, state.cmd_data[2 * state.cmd_cur + i]);
	return true;
}

// Restores the positions and the pending words into `state.cmd_data`; returns
// false, leaving the state empty, for a payload outside the bounds.
inline bool decode_command_ingest(CommandIngestState &state, const uint8_t *in)
{
	uint32_t cur = get_ingest_word(in + 0);
	uint32_t ptr = get_ingest_word(in + 4);
	state.cmd_cur = 0;
	state.cmd_ptr = 0;
	if (ptr < cur || ptr - cur > CommandIngestMaxPending || ptr > CommandIngestCapacity)
		return false;
	for (uint32_t i = 0; i < 2 * (ptr - cur); i++)
		state.cmd_data[2 * cur + i] = get_ingest_word(in + 8 + 4 * i);
	state.cmd_cur = int(cur);
	state.cmd_ptr = int(ptr);
	return true;
}
}
}

#endif
