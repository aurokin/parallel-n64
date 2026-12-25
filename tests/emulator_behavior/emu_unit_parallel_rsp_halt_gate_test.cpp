/* paraLLEl-RSP runs a task whenever SP_STATUS.HALT is clear, even with BROKE
 * still set; only a BREAK in this task is a BREAK exit; a task that sets HALT
 * through its own SP_STATUS stays halted; a yield clears its transient HALT.
 * The same cases as emu_unit_cxd4_halt_gate_test, through the real JIT
 * (n64-systemtest rsp/op_break.rs and rsp/registers.rs; ares rsp.cpp).
 * MFC0 of SP_SEMAPHORE is a test-and-set; a free lock is acquired without
 * stopping the task, and only a lock held elsewhere makes the task yield
 * (ares rsp/io.cpp SP_SEMAPHORE).
 * A DMEM-to-RDRAM DMA announces each row through BeforeDramWrite before
 * writing it, so the RDRAM guard can order it (ri/rdram_guard.h). */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "m64p_plugin.h"
#include "rsp_1.1.h"
#include "rsp/rsp_state.h"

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

static uint32_t hook_address[4], hook_length[4], hook_seen[4];
static unsigned hook_calls;

static uint32_t read_address[4];
static unsigned read_calls;

static void before_dram_read(uint32_t address, uint32_t length)
{
	(void)length;
	if (read_calls < 4)
		read_address[read_calls] = address;
	++read_calls;
}

static void before_dram_write(uint32_t address, uint32_t length)
{
	if (hook_calls < 4)
	{
		hook_address[hook_calls] = address;
		hook_length[hook_calls] = length;
		hook_seen[hook_calls] = rdram[(address & 0xfff) / 4];
	}
	++hook_calls;
}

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
	info.BeforeDramWrite = before_dram_write;
	info.BeforeDramRead = before_dram_read;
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
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("ran with BROKE set", sp_memory[0], 7);
	expect("BREAK status", regs[4], BROKE | HALT);
	expect("BREAK PC", regs[8] & 0xffc, 0xc);

	/* HALT does. */
	reset(HALT);
	instruction(0, 0x34010007);
	instruction(4, 0xac010000);
	instruction(8, 0x0000000d);
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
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
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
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
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("self-halt status", regs[4], HALT);
	expect("self-halt stops", sp_memory[0], 0);
	expect("self-halt PC", regs[8] & 0xffc, 0x8);

	/* BREAK in the delay slot of a taken branch stops at the target. */
	reset(0);
	instruction(0, 0x10000006); /* BEQ zero, zero, +6 */
	instruction(4, 0x0000000d); /* BREAK */
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("delay-slot BREAK PC", regs[8] & 0xffc, 0x1c);
	expect("delay-slot BREAK status", regs[4], BROKE | HALT);

	/* Acquiring a free semaphore returns 0, sets it, and the task runs on
	 * to its BREAK in the same call (audio microcodes take it around every
	 * DMA). */
	reset(0);
	instruction(0, 0x40013800);  /* MFC0 at, SP_SEMAPHORE */
	instruction(4, 0x40023800);  /* MFC0 v0, SP_SEMAPHORE */
	instruction(8, 0xac010000);  /* SW at, 0(zero) */
	instruction(12, 0xac020004); /* SW v0, 4(zero) */
	instruction(16, 0x0000000d); /* BREAK */
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("free semaphore reads 0", sp_memory[0], 0);
	expect("the read set it", sp_memory[1], 1);
	expect("semaphore left set", regs[7], 1);
	expect("acquire does not stop the task", regs[4], BROKE | HALT);
	expect("acquire PC", regs[8] & 0xffc, 0x14);

	/* The task releases it with MTC0. */
	reset(0);
	instruction(0, 0x40013800);  /* MFC0 at, SP_SEMAPHORE */
	instruction(4, 0x40803800);  /* MTC0 zero, SP_SEMAPHORE */
	instruction(8, 0x0000000d);
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("released", regs[7], 0);
	expect("release status", regs[4], BROKE | HALT);

	/* A semaphore the CPU holds: the spinning task yields (HALT cleared,
	 * not a BREAK exit) with the PC in its spin loop, and acquires the lock
	 * once the CPU has released it. */
	reset(0);
	regs[7] = 1;
	instruction(0, 0x40013800);  /* loop: MFC0 at, SP_SEMAPHORE */
	instruction(4, 0x1420fffe);  /* BNE at, zero, loop */
	instruction(8, 0x00000000);  /* NOP */
	instruction(12, 0x34020001); /* ORI v0, zero, 1 */
	instruction(16, 0xac020000); /* SW v0, 0(zero) */
	instruction(20, 0x0000000d);
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("held semaphore yields", regs[4], 0);
	expect("yield before the critical section", sp_memory[0], 0);
	expect("yield PC in the spin loop", (regs[8] & 0xffc) < 0xc, 1);
	regs[7] = 0; /* the CPU releases the lock */
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("acquired after release", sp_memory[0], 1);
	expect("lock held by the task", regs[7], 1);
	expect("finished", regs[4], BROKE | HALT);

	/* Two 8-byte rows from DMEM 0x100 to RDRAM 0x80 and 0x90 (skip 8). */
	reset(0);
	hook_calls = 0;
	std::memset(rdram, 0, sizeof(rdram));
	rdram[0x80 / 4] = 0x0a0a0a0a;
	rdram[0x90 / 4] = 0x0b0b0b0b;
	sp_memory[0x100 / 4] = 0x11111111;
	sp_memory[0x108 / 4] = 0x22222222;
	instruction(0, 0x34010100);  /* ORI at, zero, 0x100 */
	instruction(4, 0x40810000);  /* MTC0 at, SP_MEM_ADDR */
	instruction(8, 0x34010080);  /* ORI at, zero, 0x80 */
	instruction(12, 0x40810800); /* MTC0 at, SP_DRAM_ADDR */
	instruction(16, 0x3c010080); /* LUI at, 0x80: skip 8 */
	instruction(20, 0x34211007); /* ORI at, at, 0x1007: two rows of 8 */
	instruction(24, 0x40811800); /* MTC0 at, SP_WR_LEN */
	instruction(28, 0x0000000d);
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("hook calls", hook_calls, 2);
	expect("row 0 span", hook_address[0], 0x80);
	expect("row 0 length", hook_length[0], 8);
	expect("row 0 old word", hook_seen[0], 0x0a0a0a0a);
	expect("row 1 span", hook_address[1], 0x90);
	expect("row 1 old word", hook_seen[1], 0x0b0b0b0b);
	expect("row 1 written", rdram[0x90 / 4], 0x22222222);
	expect("no read hook for DMEM to RDRAM", read_calls, 0);

	/* And back: RDRAM to DMEM announces each row before reading it. */
	reset(0);
	read_calls = 0;
	hook_calls = 0;
	instruction(0, 0x34010200);  /* ORI at, zero, 0x200 */
	instruction(4, 0x40810000);  /* MTC0 at, SP_MEM_ADDR */
	instruction(8, 0x34010080);  /* ORI at, zero, 0x80 */
	instruction(12, 0x40810800); /* MTC0 at, SP_DRAM_ADDR */
	instruction(16, 0x3c010080); /* LUI at, 0x80: skip 8 */
	instruction(20, 0x34211007); /* ORI at, at, 0x1007: two rows of 8 */
	instruction(24, 0x40811000); /* MTC0 at, SP_RD_LEN */
	instruction(28, 0x0000000d);
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("read hook calls", read_calls, 2);
	expect("read row 0", read_address[0], 0x80);
	expect("read row 1", read_address[1], 0x90);
	expect("no write hook for RDRAM to DMEM", hook_calls, 0);
	expect("row read", sp_memory[0x208 / 4], 0x22222222);

	/* A task that never ends stops when its budget is spent: still running, at
	 * a PC it can go on from, and not taken for a yield or a BREAK exit. */
	reset(BROKE);
	instruction(0, 0x08000000); /* J 0 */
	expect("endless loop", parallelRSPDoRspCycles(1000), RSP_TASK_SPENT);
	expect("endless loop status", regs[4], BROKE);
	expect("endless loop PC", regs[8] & 0xffc, 0);

	/* The same through a register jump, which ends a compiled region. */
	reset(0);
	instruction(4, 0x34010004); /* ORI at, zero, 4 */
	instruction(8, 0x00200008); /* JR at */
	expect("endless register jump", parallelRSPDoRspCycles(1000), RSP_TASK_SPENT);
	expect("endless register jump status", regs[4], 0);

	/* A transfer costs its time on the bus too: a loop of 1 MiB transfers used
	 * to start hundreds of them before its instructions had used up this. */
	for (unsigned to_rdram = 0; to_rdram < 2; ++to_rdram)
	{
		reset(0);
		hook_calls = read_calls = 0;
		instruction(0, 0x3c01000f);  /* LUI at, 0xf */
		instruction(4, 0x3421ffff);  /* ORI at, at, 0xffff: 256 rows of 4 KiB */
		instruction(8, 0x3c020080);  /* LUI v0, 0x80: past the end of RDRAM */
		instruction(12, 0x40820800); /* MTC0 v0, SP_DRAM_ADDR */
		instruction(16, to_rdram ? 0x40811800 : 0x40811000); /* MTC0 at, SP_WR_LEN or SP_RD_LEN */
		instruction(20, 0x08000003); /* J 12 */
		expect("endless transfers", parallelRSPDoRspCycles(3000), RSP_TASK_SPENT);
		expect("endless transfers status", regs[4], 0);
		expect("endless transfers rows", hook_calls + read_calls, 256);
	}

	/* Nothing is lost or done twice where a long task is interrupted. */
	reset(0);
	instruction(0, 0x34024e20);  /* ORI v0, zero, 20000 */
	instruction(4, 0x34010000);  /* ORI at, zero, 0 */
	instruction(8, 0x34030000);  /* ORI v1, zero, 0 */
	instruction(12, 0x20210001); /* ADDI at, at, 1 */
	instruction(16, 0x1422fffe); /* BNE at, v0, -2 */
	instruction(20, 0x20630001); /* ADDI v1, v1, 1 */
	instruction(24, 0xac010000); /* SW at, 0(zero) */
	instruction(28, 0xac030004); /* SW v1, 4(zero) */
	instruction(32, 0x0000000d); /* BREAK */
	{
		unsigned turns = 0;

		while (parallelRSPDoRspCycles(1000) == RSP_TASK_SPENT && turns < 1000)
			++turns;
		expect("long task took several turns", turns > 10 && turns < 1000, 1);
	}
	expect("long task iterations", sp_memory[0], 20000);
	expect("long task delay slots", sp_memory[1], 20000);
	expect("long task status", regs[4], BROKE | HALT);

	/* A task that waits for a frozen RDP gives the RSP back; what it waits for
	 * can only come from the CPU. It goes on from there after the unfreeze. */
	reset(0);
	regs[19] = 2; /* DPC_STATUS: FREEZE */
	instruction(0, 0x34020000);  /* ORI v0, zero, 0 */
	instruction(4, 0x40015000);  /* loop: MFC0 at, DPC_CURRENT */
	instruction(8, 0x1020fffe);  /* BEQ at, zero, loop */
	instruction(12, 0x20420001); /* ADDI v0, v0, 1 */
	instruction(16, 0xac020000); /* SW v0, 0(zero) */
	instruction(20, 0x0000000d); /* BREAK */
	expect("wait for a frozen RDP", parallelRSPDoRspCycles(RSP_TASK_UNLIMITED), RSP_TASK_NEEDS_RDP);
	expect("waiting task is running", regs[4], 0);
	regs[19] = 0;
	regs[18] = 0x100;
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("goes on after the unfreeze", regs[4], BROKE | HALT);
	expect("no poll lost or done twice", sp_memory[0], RSP_FROZEN_POLLS + 1);

	/* A COP0 write between the reads is work done, not a wait. */
	reset(0);
	regs[19] = 2;
	instruction(0, 0x34020400);  /* ORI v0, zero, 1024 */
	instruction(4, 0x40015800);  /* loop: MFC0 at, DPC_STATUS */
	instruction(8, 0x40803800);  /* MTC0 zero, SP_SEMAPHORE */
	instruction(12, 0x2042ffff); /* ADDI v0, v0, -1 */
	instruction(16, 0x1440fffc); /* BNE v0, zero, loop */
	instruction(20, 0x00000000); /* NOP */
	instruction(24, 0x0000000d);
	parallelRSPDoRspCycles(RSP_TASK_UNLIMITED);
	expect("looks at a frozen RDP run on", regs[4], BROKE | HALT);

	return 0;
}
