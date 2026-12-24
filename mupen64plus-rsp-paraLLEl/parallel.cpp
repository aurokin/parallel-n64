#ifdef DEBUG_JIT
#include "debug_rsp.hpp"
#else
#include "rsp_jit.hpp"
#endif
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
	static unsigned run_slice(unsigned instructions, bool private_only)
	{
		if (!instructions || (*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT))
			return 0;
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
		state.remaining = state.granted = instructions;
		state.private_only = private_only;
		state.dma_pending = state.dma_status && state.dma_status(0) != 0;
		auto *timing = RSP::cpu.get_timing();
		// The second half of a pair is already paid for; a region exit
		// between the halves (a DMA, say) must not leave it for later.
		while ((state.remaining || (timing && timing->state.paired)) &&
		       !(*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT))
			if (RSP::cpu.run() == RSP::MODE_BUDGET)
				break;
		state.private_only = false;
		*RSP::rsp.SP_PC_REG = 0x04001000 | (state.pc & 0xffc);
		return instructions - state.remaining;
	}

	EXPORT void CALL parallelRSPSetStallTiming(int enabled)
	{
		RSP::cpu.set_stalls(enabled != 0);
	}

	EXPORT unsigned CALL parallelRSPRunPrivate(unsigned instructions)
	{
		return run_slice(instructions, true);
	}

	EXPORT void CALL parallelRSPRunSlice(unsigned instructions)
	{
		run_slice(instructions, false);
	}

	EXPORT unsigned int CALL parallelRSPDoRspCycles(unsigned int cycles)
	{
		// Only HALT keeps the RSP from running; BROKE is a status flag.
		if (*RSP::rsp.SP_STATUS_REG & SP_STATUS_HALT)
			return 0;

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
