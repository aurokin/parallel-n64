#ifdef DEBUG_JIT
#include "debug_rsp.hpp"
#else
#include "rsp_jit.hpp"
#endif
#include <algorithm>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "m64p_plugin.h"
#include "rsp_1.1.h"
#include "rsp/rsp_state.h"

#define RSP_PARALLEL_VERSION 0x0101
#define RSP_PLUGIN_API_VERSION 0x020000

namespace RSP
{
RSP_INFO rsp;
#ifdef DEBUG_JIT
RSP::CPU cpu;
#else
RSP::JIT::CPU cpu;
#endif
int MFC0_count[32];
int SP_STATUS_TIMEOUT;
// Reads of DPC_CURRENT and DPC_STATUS under a freeze since the last MTC0.
unsigned frozen_polls;
// Set by an RSP write of SET_HALT to its own SP_STATUS (rsp/cp0.cpp).
bool halted_by_mtc0;
static bool external_imem_changed = true;
} // namespace RSP

extern "C"
{
	// Hack entry point to use when loading savestates when we're tracing.
	void rsp_clear_registers()
	{
		memset(RSP::cpu.get_state().sr, 0, sizeof(uint32_t) * 32);
		memset(&RSP::cpu.get_state().cp2, 0, sizeof(RSP::cpu.get_state().cp2));
	}

#ifdef INTENSE_DEBUG
	// Need super-fast hash here.
	static uint64_t hash_imem(const uint8_t *data, size_t size)
	{
		uint64_t h = 0xcbf29ce484222325ull;
		size_t i;
		for (i = 0; i < size; i++)
			h = (h * 0x100000001b3ull) ^ data[i];
		return h;
	}

	void log_rsp_mem_parallel(void)
	{
		fprintf(stderr, "IMEM HASH: 0x%016llx\n", hash_imem(RSP::rsp.IMEM, 0x1000));
		fprintf(stderr, "DMEM HASH: 0x%016llx\n", hash_imem(RSP::rsp.DMEM, 0x1000));
	}
#endif

	// Running ahead. The core grants the RSP its clocks in slices of a few
	// dozen, because the CPU may look at it, or it at the CPU, at any time.
	// Hardly any slice holds such a moment, and stopping costs more than the
	// slice: the registers go back to memory, a block is cut in two. So when
	// the clocks granted end, the RSP goes on, up to the next instruction
	// another processor can see (as in a private run), and the slices that
	// follow are paid from what it has done.
	//
	// The machine must not be able to tell. Until the grants catch up, DMEM and
	// the register file are ahead of what the core has granted, and `ahead`
	// keeps the RSP as it was where it left the grants. ahead_settle goes back
	// there and runs exactly the clocks granted. That happens
	//  - when the core is about to look (parallelRSPSettle, and GetState), and
	//  - when a register the RSP can read has changed: what it has read ahead
	//    may be wrong. It is run again up to now with the old values.
	// IMEM is not kept, as a private run cannot start the DMA that would
	// change it, and the core settles before it changes IMEM itself.
	static const unsigned AHEAD_CLOCKS = 2048;
	static struct
	{
		bool active;
		unsigned spent;   // clocks run since the RSP was kept
		unsigned granted; // how many of them the core has granted
		uint32_t cr[16];
		uint32_t pc_reg;
		// The RSP where it left the grants.
		uint32_t pc, has_delay_slot, branch_target;
		uint32_t sr[33];
		rsp_pipeline_state pipeline;
		RSP::CP2 cp2;
		alignas(64) uint8_t dmem[DMEM_SIZE];
	} ahead;

	// Runs until the budget is spent, the task halts, or a private run meets an
	// instruction it must not issue.
	static void run_budget(unsigned clocks, bool private_only, bool whole_blocks)
	{
		auto &state = RSP::cpu.get_state();
		state.remaining = clocks;
		state.private_only = private_only;
		state.whole_blocks = whole_blocks;
		const auto *timing = RSP::cpu.get_timing();
		// The second half of a pair is already paid for; a region exit
		// between the halves (a DMA, say) must not leave it for later.
		while ((state.remaining || (timing && timing->state.paired)) &&
		       !(*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT))
			if (RSP::cpu.run() == RSP::MODE_BUDGET)
				break;
		state.private_only = false;
		state.whole_blocks = false;
	}

	static void write_pc()
	{
		*RSP::rsp.SP_PC_REG = 0x04001000 | (RSP::cpu.get_state().pc & 0xffc);
	}

	// The registers the RSP reads. The core has them in two arrays of eight,
	// SP and DPC, and then they are compared and kept as such: the slices
	// that find the RSP ahead do little else.
	static bool cr_in_arrays;

	static void find_cr_arrays()
	{
		uint32_t *const *cr = RSP::cpu.get_state().cp0.cr;
		cr_in_arrays = true;
		for (unsigned i = 0; i < 16; i++)
			cr_in_arrays = cr_in_arrays && cr[i] == cr[i & 8] + (i & 7);
	}

	static void keep_registers()
	{
		uint32_t *const *cr = RSP::cpu.get_state().cp0.cr;
		ahead.pc_reg = *RSP::rsp.SP_PC_REG;
		if (cr_in_arrays)
		{
			memcpy(ahead.cr, cr[0], 32);
			memcpy(ahead.cr + 8, cr[8], 32);
			return;
		}
		for (unsigned i = 0; i < 16; i++)
			ahead.cr[i] = *cr[i];
	}

	static bool registers_kept()
	{
		uint32_t *const *cr = RSP::cpu.get_state().cp0.cr;
		if (ahead.pc_reg != *RSP::rsp.SP_PC_REG)
			return false;
		if (cr_in_arrays)
			return !memcmp(ahead.cr, cr[0], 32) && !memcmp(ahead.cr + 8, cr[8], 32);
		for (unsigned i = 0; i < 16; i++)
			if (ahead.cr[i] != *cr[i])
				return false;
		return true;
	}

	// Goes on from the end of a slice of which `granted` clocks are left, and
	// returns how many the caller still has to run.
	static unsigned ahead_start(unsigned granted)
	{
		auto &state = RSP::cpu.get_state();
		// The end of an SP DMA is not certain before it has passed: an access
		// of the CPU to RDRAM moves it. So while one runs at the end of the
		// grants, nothing is read ahead that shows it. When none does the
		// answer is no for as long as the RSP can be ahead, since only the
		// ordinary slices start one, and the core settles before it does.
		state.hold_clock = state.dma_status && state.dma_status(int32_t(state.granted - granted)) != 0;
		if (!RSP::cpu.next_block_private())
		{
			state.hold_clock = false;
			return granted;
		}
		ahead.pc = state.pc;
		ahead.has_delay_slot = state.has_delay_slot;
		ahead.branch_target = state.branch_target;
		memcpy(ahead.sr, state.sr, sizeof(ahead.sr));
		ahead.pipeline = RSP::cpu.get_timing()->state;
		ahead.cp2 = state.cp2;
		// The largest cost of running ahead. With a size the compiler knows it
		// is a REP MOVS, which is slower than the library's copy.
		static const volatile size_t dmem_size = DMEM_SIZE;
		memcpy(ahead.dmem, state.dmem, dmem_size);
		keep_registers();

		const bool dma_pending = state.dma_pending;
		state.dma_pending = false;
		run_budget(AHEAD_CLOCKS, true, true);
		state.dma_pending = dma_pending;
		state.hold_clock = false;
		ahead.spent = AHEAD_CLOCKS - state.remaining;
		ahead.granted = granted;
		ahead.active = ahead.spent > granted;
		// Not even past the clocks granted: what has run is simply done.
		return ahead.active ? 0 : granted - ahead.spent;
	}

	// The RSP exactly as the clocks granted leave it.
	static void ahead_settle()
	{
		if (!ahead.active)
			return;
		ahead.active = false;
		auto &state = RSP::cpu.get_state();
		if (ahead.granted != ahead.spent)
		{
			state.pc = ahead.pc;
			state.has_delay_slot = ahead.has_delay_slot;
			state.branch_target = ahead.branch_target;
			memcpy(state.sr, ahead.sr, sizeof(ahead.sr));
			RSP::cpu.get_timing()->state = ahead.pipeline;
			state.cp2 = ahead.cp2;
			memcpy(state.dmem, ahead.dmem, DMEM_SIZE);
			state.resume_entry = nullptr;

			uint32_t *now[16];
			for (unsigned i = 0; i < 16; i++)
			{
				now[i] = state.cp0.cr[i];
				state.cp0.cr[i] = &ahead.cr[i];
			}
			state.dma_pending = false; // as when it ran ahead
			run_budget(ahead.granted, true, false);
			for (unsigned i = 0; i < 16; i++)
				state.cp0.cr[i] = now[i];
		}
		write_pc();
	}

	EXPORT void CALL parallelRSPIMEMChanged(void)
	{
		RSP::external_imem_changed = true;
		RSP::cpu.get_state().resume_entry = nullptr;
	}

	// Spends up to `instructions` RSP clocks of the Count budget and returns
	// how many it spent: one per instruction, or with stall timing what the
	// pipeline needs. A private run also stops before BREAK, any MTC0 or a
	// semaphore read, the instructions another processor can observe or that
	// read state with a side effect (rsp_plugin_functions.runPrivate).
	static unsigned run_slice(unsigned instructions, bool private_only, bool may_run_ahead)
	{
		if (!instructions || (*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT))
			return 0;
		unsigned left = instructions;
		if (ahead.active)
		{
			if (registers_kept())
			{
				const unsigned done = std::min(left, ahead.spent - ahead.granted);
				ahead.granted += done;
				left -= done;
				if (!left)
					return instructions;
			}
			ahead_settle();
		}

		RSP::cpu.set_budgeted(true);
		if (RSP::external_imem_changed)
		{
			RSP::cpu.invalidate_imem();
			RSP::external_imem_changed = false;
		}
		auto &state = RSP::cpu.get_state();
		uint32_t pc = *RSP::rsp.SP_PC_REG & 0xffc;
		if (state.pc != pc) state.resume_entry = nullptr;
		state.pc = pc;
		// For the DMA bits of SP_STATUS: where in its grant the RSP is, and
		// whether a DMA may still be running at some time in it.
		state.granted = instructions;
		state.dma_pending = state.dma_status && state.dma_status(0) != 0;
		may_run_ahead = may_run_ahead && !private_only && RSP::cpu.get_timing();
		run_budget(left, private_only, may_run_ahead);
		write_pc();
		if (may_run_ahead && !(*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT))
		{
			left = ahead_start(state.remaining);
			if (ahead.active)
				return instructions;
			if (left)
				run_budget(left, false, false);
			else
				state.remaining = 0;
			write_pc();
		}
		return instructions - state.remaining;
	}

	EXPORT void CALL parallelRSPSetStallTiming(int enabled)
	{
		ahead_settle();
		RSP::cpu.set_stalls(enabled != 0);
	}

	EXPORT unsigned CALL parallelRSPRunPrivate(unsigned instructions)
	{
		return run_slice(instructions, true, false);
	}

	EXPORT void CALL parallelRSPRunSlice(unsigned instructions)
	{
		run_slice(instructions, false, false);
		ahead_settle();
	}

	EXPORT void CALL parallelRSPRunSliceAhead(unsigned instructions)
	{
		run_slice(instructions, false, true);
	}

	EXPORT void CALL parallelRSPSettle(void)
	{
		ahead_settle();
	}

	EXPORT unsigned int CALL parallelRSPDoRspCycles(unsigned int cycles)
	{
		// Only HALT keeps the RSP from running; BROKE is a status flag.
		if (*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT)
			return 0;

		ahead_settle();
		RSP::external_imem_changed = true;
		RSP::cpu.set_budgeted(false);
		RSP::cpu.get_state().remaining = cycles < RSP_TASK_UNLIMITED ? cycles : RSP_TASK_UNLIMITED;

		// We don't know if Mupen from the outside invalidated our IMEM.
		RSP::cpu.invalidate_imem();

		// Run CPU until we either break or we need to fire an IRQ.
		RSP::cpu.get_state().pc = *RSP::rsp.SP_PC_REG & 0xfff;

#ifdef INTENSE_DEBUG
		fprintf(stderr, "RUN TASK: %u\n", RSP::cpu.get_state().pc);
		log_rsp_mem_parallel();
#endif

		for (auto &count : RSP::MFC0_count)
			count = 0;
		RSP::frozen_polls = 0;

		bool broke = false, spent = false;
		RSP::halted_by_mtc0 = false;
		while (!spent && !(*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT))
		{
			auto mode = RSP::cpu.run();
			spent = mode == RSP::MODE_BUDGET;
			if (mode == RSP::MODE_BREAK)
				broke = true;
			if (mode == RSP::MODE_CHECK_FLAGS && (*RSP::cpu.get_state().cp0.irq & 1))
				break;
		}

		*RSP::rsp.SP_PC_REG = 0x04001000 | (RSP::cpu.get_state().pc & 0xffc);

		if (spent)
			return RSP_TASK_SPENT;
		if (RSP::frozen_polls >= RSP_FROZEN_POLLS)
		{
			*RSP::rsp.SP_STATUS_REG &= ~SP_STATUS_HALT;
			return RSP_TASK_NEEDS_RDP;
		}
		// From CXD4. A BROKE left over from an earlier task does not make
		// this one a BREAK exit.
		if (broke)
			return cycles;
		// The task halted itself through SP_STATUS; it stays halted.
		if (RSP::halted_by_mtc0 && (*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT))
		{
			if (*RSP::cpu.get_state().cp0.irq & 1)
				RSP::rsp.CheckInterrupts();
			return cycles;
		}
		else if (*RSP::cpu.get_state().cp0.irq & 1)
			RSP::rsp.CheckInterrupts();
		/* Every other stop is a yield: the HALT left by an internal MFC0
		 * timeout or semaphore guard (cp0.cpp), or the loop exit on a raised
		 * interrupt, only ends the run loop above, so it is cleared below and
		 * the core treats the task as still running (do_SP_Task locks it and
		 * resumes it on a later SP_STATUS write). Returning with that HALT
		 * set would make the core take the task as finished; the CPU would
		 * never resume it, which deadlocked Gauntlet Legends, World Driver
		 * Championship and Stunt Racer 64 after their first yielding task.
		 * Only the BREAK and self-halt exits above return with HALT kept. */
		else if (*RSP::rsp.SP_SEMAPHORE_REG != 0) // Semaphore lock fixes.
		{
		}
		else
			RSP::SP_STATUS_TIMEOUT = 16; // From now on, wait 16 times, not 0x7fff

		// CPU restarts with the correct SIGs.
		*RSP::rsp.SP_STATUS_REG &= ~SP_STATUS_HALT;

		return cycles;
	}

	EXPORT m64p_error CALL parallelRSPPluginGetVersion(m64p_plugin_type *PluginType, int *PluginVersion,
	                                                   int *APIVersion, const char **PluginNamePtr, int *Capabilities)
	{
		/* set version info */
		if (PluginType != NULL)
			*PluginType = M64PLUGIN_RSP;

		if (PluginVersion != NULL)
			*PluginVersion = RSP_PARALLEL_VERSION;

		if (APIVersion != NULL)
			*APIVersion = RSP_PLUGIN_API_VERSION;

		if (Capabilities != NULL)
			*Capabilities = 0;

		return M64ERR_SUCCESS;
	}

	EXPORT void CALL parallelRSPRomClosed(void)
	{
		*RSP::rsp.SP_PC_REG = 0x00000000;
	}

	EXPORT int CALL parallelRSPGetState(struct rsp_arch_state *out)
	{
		ahead_settle();
		const RSP::CPUState &state = RSP::cpu.get_state();
		for (unsigned r = 0; r < 32; r++)
			out->sr[r] = state.sr[r];
		out->sr[0] = 0;
		for (unsigned r = 0; r < 32; r++)
			for (unsigned i = 0; i < 8; i++)
				out->vr[r][i] = state.cp2.regs[r].e[i];
		for (unsigned i = 0; i < 8; i++)
		{
			out->acc[0][i] = state.cp2.acc.e[RSP::RSP_ACC_HI + i];
			out->acc[1][i] = state.cp2.acc.e[RSP::RSP_ACC_MD + i];
			out->acc[2][i] = state.cp2.acc.e[RSP::RSP_ACC_LO + i];
		}
		out->vco = uint16_t(rsp_get_flags(state.cp2.flags[RSP::RSP_VCO].e));
		out->vcc = uint16_t(rsp_get_flags(state.cp2.flags[RSP::RSP_VCC].e));
		out->vce = uint16_t(rsp_get_flags(state.cp2.flags[RSP::RSP_VCE].e));
		out->div_in = uint16_t(state.cp2.div_in);
		out->div_out = uint16_t(state.cp2.div_out);
		out->dp = uint8_t(state.cp2.dp_flag & 1);
		out->pending_branch = state.has_delay_slot != 0;
		out->branch_target = state.has_delay_slot ? state.branch_target & 0xffc : 0;
		out->status_timeout = uint32_t(RSP::SP_STATUS_TIMEOUT);
		if (auto *timing = RSP::cpu.get_timing())
			rsp_timing_export(timing, &out->pipeline);
		else
			out->pipeline = {};
		return 1;
	}

	EXPORT void CALL parallelRSPSetState(const struct rsp_arch_state *in)
	{
		ahead.active = false;
		RSP::CPUState &state = RSP::cpu.get_state();
		for (unsigned r = 0; r < 32; r++)
			state.sr[r] = in->sr[r];
		state.sr[0] = 0;
		for (unsigned r = 0; r < 32; r++)
			for (unsigned i = 0; i < 8; i++)
				state.cp2.regs[r].e[i] = in->vr[r][i];
		for (unsigned i = 0; i < 8; i++)
		{
			state.cp2.acc.e[RSP::RSP_ACC_HI + i] = in->acc[0][i];
			state.cp2.acc.e[RSP::RSP_ACC_MD + i] = in->acc[1][i];
			state.cp2.acc.e[RSP::RSP_ACC_LO + i] = in->acc[2][i];
		}
		rsp_set_flags(state.cp2.flags[RSP::RSP_VCO].e, in->vco);
		rsp_set_flags(state.cp2.flags[RSP::RSP_VCC].e, in->vcc);
		rsp_set_flags(state.cp2.flags[RSP::RSP_VCE].e, in->vce);
		state.cp2.div_in = int16_t(in->div_in);
		state.cp2.div_out = int16_t(in->div_out);
		state.cp2.dp_flag = int8_t(in->dp ? 1 : 0);
		state.resume_entry = nullptr;
		state.has_delay_slot = in->pending_branch != 0;
		state.branch_target = in->branch_target;
		RSP::SP_STATUS_TIMEOUT = int(in->status_timeout);
		if (auto *timing = RSP::cpu.get_timing())
			rsp_timing_import(timing, &in->pipeline);
	}

	EXPORT void CALL parallelRSPInitiateRSP(RSP_INFO Rsp_Info, unsigned int *CycleCount)
	{
		if (CycleCount)
			*CycleCount = 0;

		if (Rsp_Info.DMEM == Rsp_Info.IMEM) /* usually dummy RSP data for testing */
			return; /* DMA is not executed just because plugin initiates. */

		ahead.active = false;
		RSP::external_imem_changed = true;
		RSP::cpu.get_state().resume_entry = nullptr;
		RSP::rsp = Rsp_Info;
		*RSP::rsp.SP_PC_REG = 0x04001000 & 0x00000FFF; /* task init bug on Mupen64 */

		auto **cr = RSP::cpu.get_state().cp0.cr;
		cr[0x0] = RSP::rsp.SP_MEM_ADDR_REG;
		cr[0x1] = RSP::rsp.SP_DRAM_ADDR_REG;
		cr[0x2] = RSP::rsp.SP_RD_LEN_REG;
		cr[0x3] = RSP::rsp.SP_WR_LEN_REG;
		cr[0x4] = RSP::rsp.SP_STATUS_REG;
		cr[0x5] = RSP::rsp.SP_DMA_FULL_REG;
		cr[0x6] = RSP::rsp.SP_DMA_BUSY_REG;
		cr[0x7] = RSP::rsp.SP_SEMAPHORE_REG;
		cr[0x8] = RSP::rsp.DPC_START_REG;
		cr[0x9] = RSP::rsp.DPC_END_REG;
		cr[0xA] = RSP::rsp.DPC_CURRENT_REG;
		cr[0xB] = RSP::rsp.DPC_STATUS_REG;
		cr[0xC] = RSP::rsp.DPC_CLOCK_REG;
		cr[0xD] = RSP::rsp.DPC_BUFBUSY_REG;
		cr[0xE] = RSP::rsp.DPC_PIPEBUSY_REG;
		cr[0xF] = RSP::rsp.DPC_TMEM_REG;
		find_cr_arrays();

		*cr[RSP::CP0_REGISTER_SP_STATUS] = SP_STATUS_HALT;
		RSP::cpu.get_state().cp0.irq = RSP::rsp.MI_INTR_REG;

		// From CXD4.
		RSP::SP_STATUS_TIMEOUT = 0x7fff;

		RSP::cpu.set_dmem(reinterpret_cast<uint32_t *>(Rsp_Info.DMEM));
		RSP::cpu.set_imem(reinterpret_cast<uint32_t *>(Rsp_Info.IMEM));
		RSP::cpu.set_rdram(reinterpret_cast<uint32_t *>(Rsp_Info.RDRAM));
		RSP::cpu.get_state().before_dram_write = Rsp_Info.BeforeDramWrite;
		RSP::cpu.get_state().before_dram_read = Rsp_Info.BeforeDramRead;
		RSP::cpu.get_state().before_dma = Rsp_Info.BeforeDma;
		RSP::cpu.get_state().dma_status = Rsp_Info.DmaStatus;
	}

#ifndef DEBUG_JIT
	// Selects the recompiler's code generation level (RSP::JIT::CPU) when
	// `level` is one, and returns how many levels this host has. Level 0 is
	// the reference mode. Not part of the plugin API: the differential test
	// compares the levels through it.
	EXPORT unsigned int CALL parallelRSPSetCodegenLevel(unsigned int level)
	{
		RSP::cpu.set_codegen_level(level);
		return RSP::JIT::CPU::codegen_level_count();
	}
#endif
}
