/* paraLLEl-RSP runs a task whenever SP_STATUS.HALT is clear, even with BROKE
 * still set; only a BREAK in this task is a BREAK exit; a task that sets HALT
 * through its own SP_STATUS stays halted; a yield clears its transient HALT.
 * The same cases as emu_unit_cxd4_halt_gate_test, through the real JIT
 * (n64-systemtest rsp/op_break.rs and rsp/registers.rs; ares rsp.cpp). */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "m64p_plugin.h"
#include "rsp_1.1.h"

#define HALT 0x1u
#define BROKE 0x2u

namespace RSP
{
extern int SP_STATUS_TIMEOUT;
}

extern "C"
{
unsigned int parallelRSPDoRspCycles(unsigned int cycles);
void parallelRSPInitiateRSP(RSP_INFO info, unsigned int *cycle_count);
}

alignas(16) static uint32_t sp_memory[0x2000 / 4];
alignas(16) static uint32_t rdram[0x1000 / 4];
static uint32_t regs[32];
static unsigned interrupt_checks;

static void check_interrupts(void) { ++interrupt_checks; }

static void expect(const char *what, uint32_t actual, uint32_t expected)
{
	if (actual != expected)
	{
		std::fprintf(stderr, "%s: got %08x, expected %08x\n", what, unsigned(actual), unsigned(expected));
		std::exit(1);
	}
}

/* Register slots: 0-7 SP DMA/status/semaphore, 8 SP_PC, 9 MI_INTR, 16-23 DPC. */
static void initiate(void)
{
	RSP_INFO info = {};
	info.RDRAM = reinterpret_cast<unsigned char *>(rdram);
	info.DMEM = reinterpret_cast<unsigned char *>(sp_memory);
	info.IMEM = info.DMEM + 0x1000;
	info.SP_MEM_ADDR_REG = &regs[0];
	info.SP_DRAM_ADDR_REG = &regs[1];
	info.SP_RD_LEN_REG = &regs[2];
	info.SP_WR_LEN_REG = &regs[3];
	info.SP_STATUS_REG = &regs[4];
	info.SP_DMA_FULL_REG = &regs[5];
	info.SP_DMA_BUSY_REG = &regs[6];
	info.SP_SEMAPHORE_REG = &regs[7];
	info.SP_PC_REG = &regs[8];
	info.MI_INTR_REG = &regs[9];
	info.DPC_START_REG = &regs[16];
	info.DPC_END_REG = &regs[17];
	info.DPC_CURRENT_REG = &regs[18];
	info.DPC_STATUS_REG = &regs[19];
	info.DPC_CLOCK_REG = &regs[20];
	info.DPC_BUFBUSY_REG = &regs[21];
	info.DPC_PIPEBUSY_REG = &regs[22];
	info.DPC_TMEM_REG = &regs[23];
	info.CheckInterrupts = check_interrupts;
	parallelRSPInitiateRSP(info, nullptr);
}

static void reset(uint32_t status)
{
	std::memset(sp_memory, 0, sizeof(sp_memory));
	std::memset(regs, 0, sizeof(regs));
	regs[4] = status;
	interrupt_checks = 0;
	RSP::SP_STATUS_TIMEOUT = 0x7fff;
}

static void instruction(unsigned address, uint32_t word)
{
	sp_memory[(0x1000 + address) / 4] = word;
}

int main()
{
	initiate();

	/* BROKE left set by an earlier task does not stop the RSP. */
	reset(BROKE);
	instruction(0, 0x34010007); /* ORI at, zero, 7 */
	instruction(4, 0xac010000); /* SW at, 0(zero) */
	instruction(8, 0x0000000d); /* BREAK */
	parallelRSPDoRspCycles(100);
	expect("ran with BROKE set", sp_memory[0], 7);
	expect("BREAK status", regs[4], BROKE | HALT);
	expect("BREAK PC", regs[8] & 0xffc, 0xc);

	/* HALT does. */
	reset(HALT);
	instruction(0, 0x34010007);
	instruction(4, 0xac010000);
	instruction(8, 0x0000000d);
	parallelRSPDoRspCycles(100);
	expect("halted RSP does not run", sp_memory[0], 0);

	/* A yield with an old BROKE set: the task ran, then its transient HALT
	 * was cleared; it is not taken for a BREAK exit. */
	reset(BROKE);
	RSP::SP_STATUS_TIMEOUT = 2;
	instruction(0, 0x40012000);  /* MFC0 at, SP_STATUS */
	instruction(4, 0xac010000);  /* SW at, 0(zero) */
	instruction(8, 0x40012000);  /* MFC0 at, SP_STATUS: second poll yields */
	instruction(12, 0x34020001); /* not reached before the yield */
	instruction(16, 0xac020004); /* SW v0, 4(zero) */
	instruction(20, 0x0000000d);
	parallelRSPDoRspCycles(100);
	expect("yielding task ran", sp_memory[0], BROKE);
	expect("yield stopped before the rest", sp_memory[1], 0);
	expect("yield is not a BREAK exit", regs[4], BROKE);

	/* A task that halts itself without BREAK stays halted. */
	reset(0);
	instruction(0, 0x34010002);  /* ORI at, zero, SET_HALT */
	instruction(4, 0x40812000);  /* MTC0 at, SP_STATUS */
	instruction(8, 0x34020001);  /* not executed */
	instruction(12, 0xac020000); /* SW v0, 0(zero) */
	instruction(16, 0x0000000d);
	parallelRSPDoRspCycles(100);
	expect("self-halt status", regs[4], HALT);
	expect("self-halt stops", sp_memory[0], 0);
	expect("self-halt PC", regs[8] & 0xffc, 0x8);

	/* BREAK in the delay slot of a taken branch stops at the target. */
	reset(0);
	instruction(0, 0x10000006); /* BEQ zero, zero, +6 */
	instruction(4, 0x0000000d); /* BREAK */
	parallelRSPDoRspCycles(100);
	expect("delay-slot BREAK PC", regs[8] & 0xffc, 0x1c);
	expect("delay-slot BREAK status", regs[4], BROKE | HALT);
	return 0;
}
