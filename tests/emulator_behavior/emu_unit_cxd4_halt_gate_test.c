/* CXD4 runs a task whenever SP_STATUS.HALT is clear, even with BROKE still
 * set; only a BREAK in this task makes it a BREAK exit, and a task that sets
 * HALT through its own SP_STATUS stays halted (n64-systemtest "RSP BREAK" and
 * "SP halt itself through Status.halt"; ares rsp.cpp runs on `status.halted`
 * alone). MFC0 of SP_SEMAPHORE is a test-and-set; a free lock is acquired
 * without stopping the task, and only a lock held elsewhere makes the task
 * yield (ares rsp/io.cpp SP_SEMAPHORE). */
#include <stdio.h>
#include <stdlib.h>

#include "rsp.c"

m64p_rom_header ROM_HEADER;
void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }

static ALIGNED u32 sp_memory[0x2000 / 4];
static u32 cp0[16], pc, mi;
static unsigned interrupt_checks;

static void check_interrupts(void) { ++interrupt_checks; }

static unsigned dma_rows;
static void before_dram_access(u32 address, u32 length) { (void)address; (void)length; ++dma_rows; }

static void expect(const char *what, u32 actual, u32 expected)
{
    if (actual != expected) {
        fprintf(stderr, "%s: got %08x, expected %08x\n", what, (unsigned)actual, (unsigned)expected);
        exit(1);
    }
}

static void reset(u32 status)
{
    unsigned i;
    memset(sp_memory, 0, sizeof sp_memory);
    memset(cp0, 0, sizeof cp0);
    memset(SR, 0, sizeof SR);
    for (i = 0; i < 16; ++i)
        CR[i] = &cp0[i];
    GET_RSP_INFO(SP_PC_REG) = &pc;
    GET_RSP_INFO(SP_STATUS_REG) = &cp0[4];
    GET_RSP_INFO(SP_DMA_BUSY_REG) = &cp0[6];
    GET_RSP_INFO(SP_SEMAPHORE_REG) = &cp0[7];
    GET_RSP_INFO(MI_INTR_REG) = &mi;
    GET_RSP_INFO(DPC_STATUS_REG) = &cp0[11];
    GET_RSP_INFO(CheckInterrupts) = check_interrupts;
    DMEM = (pu8)sp_memory;
    IMEM = DMEM + 0x1000;
    pc = mi = interrupt_checks = 0;
    cp0[4] = status;
    MF_SP_STATUS_TIMEOUT = 0x7fff;
}

static void instruction(unsigned address, u32 word)
{
    sp_memory[(0x1000 + address) / 4] = word;
}

int main(void)
{
    /* BROKE left set by an earlier task does not stop the RSP. */
    reset(SP_STATUS_BROKE);
    instruction(0, 0x34010007); /* ORI r1, zero, 7 */
    instruction(4, 0x0000000d); /* BREAK */
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("ran with BROKE set", SR[1], 7);
    expect("BREAK status", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);
    expect("BREAK PC", pc & 0xffc, 0x8);

    /* HALT does. */
    reset(SP_STATUS_HALT);
    instruction(0, 0x34010007);
    instruction(4, 0x0000000d);
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("halted RSP does not run", SR[1], 0);

    /* A task that yields keeps running state even though BROKE is set:
     * the transient HALT is cleared as for any yield. */
    reset(SP_STATUS_BROKE);
    MF_SP_STATUS_TIMEOUT = 2;
    instruction(0, 0x40012000); /* MFC0 r1, SP_STATUS */
    instruction(4, 0x40012000);
    instruction(8, 0x34020001);
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("yielding task ran (its MFC0 read BROKE)", SR[1], SP_STATUS_BROKE);
    expect("yield PC", pc & 0xffc, 0x8);
    expect("yield is not a BREAK exit", cp0[4], SP_STATUS_BROKE);

    /* A task that halts itself without BREAK stays halted, unlike a yield. */
    reset(0);
    instruction(0, 0x34010002); /* ORI at, zero, SET_HALT */
    instruction(4, 0x40812000); /* MTC0 at, SP_STATUS */
    instruction(8, 0x34020001); /* not executed */
    instruction(12, 0x0000000d);
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("self-halt status", cp0[4], SP_STATUS_HALT);
    expect("self-halt stops", SR[2], 0);
    expect("self-halt PC", pc & 0xffc, 0x8);

    /* BREAK in the delay slot of a taken branch stops at the target. */
    reset(0);
    instruction(0, 0x10000006); /* BEQ zero, zero, +6 */
    instruction(4, 0x0000000d); /* BREAK */
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("delay-slot BREAK PC", pc & 0xffc, 0x1c);
    expect("delay-slot BREAK status", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);

    /* SET and CLEAR of the same field in one write change nothing (ares
     * rsp/io.cpp; the core's CPU-side write since 7ce31f30). Every pair at
     * once: HALT, INTR, SSTEP, INTR_BREAK and SIG0-7. */
    reset(SP_STATUS_SIG0 | SP_STATUS_SIG3 | SP_STATUS_INTR_BREAK);
    SR[1] = 0x01fffffbu; /* all CLEAR/SET pairs, not CLR_BROKE */
    MT_SP_STATUS(1);
    expect("set+clear status", cp0[4], SP_STATUS_SIG0 | SP_STATUS_SIG3 | SP_STATUS_INTR_BREAK);
    expect("set+clear SP interrupt", mi, 0);
    reset(0);
    mi = 1;
    MT_SP_STATUS(1);
    expect("set+clear keeps a raised SP interrupt", mi, 1);
    expect("set+clear does not halt", cp0[4], 0);

    /* Acquiring a free semaphore returns 0, sets it, and the task runs on
     * to its BREAK; the task's MTC0 releases it. */
    reset(0);
    instruction(0, 0x40013800);  /* MFC0 at, SP_SEMAPHORE */
    instruction(4, 0x40023800);  /* MFC0 v0, SP_SEMAPHORE */
    instruction(8, 0x0000000d);  /* BREAK */
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("free semaphore reads 0", SR[1], 0);
    expect("the read set it", SR[2], 1);
    expect("semaphore left set", cp0[7], 1);
    expect("acquire does not stop the task", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);
    reset(0);
    instruction(0, 0x40013800);  /* MFC0 at, SP_SEMAPHORE */
    instruction(4, 0x40803800);  /* MTC0 zero, SP_SEMAPHORE */
    instruction(8, 0x0000000d);
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("released", cp0[7], 0);

    /* A semaphore the CPU holds: the spinning task yields with its PC in
     * the spin loop, then acquires the lock once the CPU releases it. */
    reset(0);
    cp0[7] = 1;
    instruction(0, 0x40013800);  /* loop: MFC0 at, SP_SEMAPHORE */
    instruction(4, 0x1420fffe);  /* BNE at, zero, loop */
    instruction(8, 0x00000000);  /* NOP */
    instruction(12, 0x34020001); /* ORI v0, zero, 1 */
    instruction(16, 0x0000000d);
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("held semaphore yields", cp0[4], 0);
    expect("yield before the critical section", SR[2], 0);
    expect("yield PC in the spin loop", (pc & 0xffc) < 0xc, 1);
    cp0[7] = 0; /* the CPU releases the lock */
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("acquired after release", SR[2], 1);
    expect("lock held by the task", cp0[7], 1);
    expect("finished", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);

    /* A task that never ends stops when its budget is spent: still running, at
     * a PC it can go on from, and not taken for a yield or a BREAK exit. */
    reset(SP_STATUS_BROKE);
    instruction(0, 0x08000000); /* J 0 */
    expect("endless loop", cxd4DoRspCycles(1000), RSP_TASK_SPENT);
    expect("endless loop status", cp0[4], SP_STATUS_BROKE);
    expect("endless loop PC", pc & 0xffc, 0);

    /* The same through a register jump, which ends a compiled region. */
    reset(0);
    instruction(4, 0x34010004); /* ORI at, zero, 4 */
    instruction(8, 0x00200008); /* JR at */
    expect("endless register jump", cxd4DoRspCycles(1000), RSP_TASK_SPENT);
    expect("endless register jump status", cp0[4], 0);

    /* A program without a branch, such as cleared memory, runs round IMEM. */
    reset(0);
    expect("cleared IMEM", cxd4DoRspCycles(1 << 20), RSP_TASK_SPENT);
    expect("cleared IMEM status", cp0[4], 0);
    reset(0);
    instruction(0, 0x20210001);     /* ADDI at, at, 1 */
    instruction(0xffc, 0x20420001); /* ADDI v0, v0, 1 */
    while (SR[1] < 5000)
        expect("branchless program", cxd4DoRspCycles(100000), RSP_TASK_SPENT);
    expect("branchless program, both ends", SR[1] - SR[2], pc & 0xffc ? 1 : 0);

    /* Branches whose link overwrites their own operand are taken again. */
    reset(0);
    instruction(0, 0x07f1ffff); /* BGEZAL ra, itself */
    expect("BGEZAL ra to itself", cxd4DoRspCycles(1000), RSP_TASK_SPENT);
    expect("BGEZAL ra PC", pc & 0xffc, 0);
    reset(0);
    instruction(0, 0x341f0020);    /* ORI ra, zero, 0x20 */
    instruction(4, 0x03e0f809);    /* JALR ra, ra */
    instruction(8, 0x20210001);    /* ADDI at, at, 1 */
    instruction(0x20, 0x08000000); /* J 0 */
    instruction(0x24, 0xac1f0000); /* SW ra, 0(zero) */
    {
        unsigned turns;

        for (turns = 0; turns < 9; ++turns) {
            expect("JALR ra, ra", cxd4DoRspCycles(8 * turns), RSP_TASK_SPENT);
            expect("JALR ra, ra stays in its loop", (pc & 0xffc) == 4 || (pc & 0xffc) == 0x20, 1);
        }
        expect("JALR ra, ra link", sp_memory[0], 0xc);
    }
    reset(0);
    instruction(0, 0x3c1f8000);    /* LUI ra, 0x8000 */
    instruction(4, 0x07f00006);    /* BLTZAL ra, 0x20 */
    instruction(8, 0x20210001);    /* ADDI at, at, 1 */
    instruction(12, 0x0000000d);   /* BREAK: the branch was not taken */
    instruction(0x20, 0x08000000); /* J 0 */
    {
        unsigned turns;

        for (turns = 0; turns < 9; ++turns)
            expect("BLTZAL ra", cxd4DoRspCycles(8 * turns), RSP_TASK_SPENT);
    }

    /* Nothing but branches in delay slots after the first. */
    reset(0);
    instruction(0, 0x08000040);     /* J 0x100 */
    instruction(4, 0x08000080);     /* J 0x200 */
    instruction(0x100, 0x08000040); /* J 0x100 */
    instruction(0x200, 0x08000080); /* J 0x200 */
    expect("branches in delay slots", cxd4DoRspCycles(1000), RSP_TASK_SPENT);

    /* A transfer costs its time on the bus too: a loop of 1 MiB transfers used
     * to start hundreds of them before its instructions had used up this. */
    {
        unsigned to_dram;

        for (to_dram = 0; to_dram < 2; ++to_dram) {
            reset(0);
            GET_RSP_INFO(SP_RD_LEN_REG) = &cp0[2];
            GET_RSP_INFO(SP_WR_LEN_REG) = &cp0[3];
            GET_RSP_INFO(BeforeDramWrite) = before_dram_access;
            GET_RSP_INFO(BeforeDramRead) = before_dram_access;
            dma_rows = 0;
            instruction(0, 0x3c01000f);  /* LUI at, 0xf */
            instruction(4, 0x3421ffff);  /* ORI at, at, 0xffff: 256 rows of 4 KiB */
            instruction(8, 0x3c020080);  /* LUI v0, 0x80: past the end of RDRAM */
            instruction(12, 0x40820800); /* MTC0 v0, SP_DRAM_ADDR */
            instruction(16, to_dram ? 0x40811800 : 0x40811000); /* MTC0 at, SP_WR_LEN or SP_RD_LEN */
            instruction(20, 0x08000003); /* J 12 */
            expect("endless transfers", cxd4DoRspCycles(3000), RSP_TASK_SPENT);
            expect("endless transfers status", cp0[4], 0);
            expect("endless transfers rows", dma_rows, 256);
        }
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

        while (cxd4DoRspCycles(1000) == RSP_TASK_SPENT && turns < 1000)
            ++turns;
        expect("long task took several turns", turns > 10 && turns < 1000, 1);
    }
    expect("long task iterations", sp_memory[0], 20000);
    expect("long task delay slots", sp_memory[1], 20000);
    expect("long task status", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);

    /* A task that waits for a frozen RDP gives the RSP back; what it waits for
     * can only come from the CPU. It goes on from there after the unfreeze. */
    reset(0);
    cp0[11] = 2; /* DPC_STATUS: FREEZE */
    instruction(0, 0x34020000);  /* ORI v0, zero, 0 */
    instruction(4, 0x40015000);  /* loop: MFC0 at, DPC_CURRENT */
    instruction(8, 0x1020fffe);  /* BEQ at, zero, loop */
    instruction(12, 0x20420001); /* ADDI v0, v0, 1 */
    instruction(16, 0xac020000); /* SW v0, 0(zero) */
    instruction(20, 0x0000000d); /* BREAK */
    expect("wait for a frozen RDP", cxd4DoRspCycles(RSP_TASK_UNLIMITED), RSP_TASK_NEEDS_RDP);
    expect("waiting task is running", cp0[4], 0);
    cp0[11] = 0;
    cp0[10] = 0x100;
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("goes on after the unfreeze", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);
    expect("no poll lost or done twice", sp_memory[0], RSP_FROZEN_POLLS + 1);

    /* A COP0 write between the reads is work done, not a wait. */
    reset(0);
    cp0[11] = 2;
    instruction(0, 0x34020400);  /* ORI v0, zero, 1024 */
    instruction(4, 0x40015800);  /* loop: MFC0 at, DPC_STATUS */
    instruction(8, 0x40803800);  /* MTC0 zero, SP_SEMAPHORE */
    instruction(12, 0x2042ffff); /* ADDI v0, v0, -1 */
    instruction(16, 0x1440fffc); /* BNE v0, zero, loop */
    instruction(20, 0x00000000); /* NOP */
    instruction(24, 0x0000000d);
    cxd4DoRspCycles(RSP_TASK_UNLIMITED);
    expect("looks at a frozen RDP run on", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);

    return 0;
}
