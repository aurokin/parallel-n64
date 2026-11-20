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
    cxd4DoRspCycles(100);
    expect("ran with BROKE set", SR[1], 7);
    expect("BREAK status", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);
    expect("BREAK PC", pc & 0xffc, 0x8);

    /* HALT does. */
    reset(SP_STATUS_HALT);
    instruction(0, 0x34010007);
    instruction(4, 0x0000000d);
    cxd4DoRspCycles(100);
    expect("halted RSP does not run", SR[1], 0);

    /* A task that yields keeps running state even though BROKE is set:
     * the transient HALT is cleared as for any yield. */
    reset(SP_STATUS_BROKE);
    MF_SP_STATUS_TIMEOUT = 2;
    instruction(0, 0x40012000); /* MFC0 r1, SP_STATUS */
    instruction(4, 0x40012000);
    instruction(8, 0x34020001);
    cxd4DoRspCycles(100);
    expect("yielding task ran (its MFC0 read BROKE)", SR[1], SP_STATUS_BROKE);
    expect("yield PC", pc & 0xffc, 0x8);
    expect("yield is not a BREAK exit", cp0[4], SP_STATUS_BROKE);

    /* A task that halts itself without BREAK stays halted, unlike a yield. */
    reset(0);
    instruction(0, 0x34010002); /* ORI at, zero, SET_HALT */
    instruction(4, 0x40812000); /* MTC0 at, SP_STATUS */
    instruction(8, 0x34020001); /* not executed */
    instruction(12, 0x0000000d);
    cxd4DoRspCycles(100);
    expect("self-halt status", cp0[4], SP_STATUS_HALT);
    expect("self-halt stops", SR[2], 0);
    expect("self-halt PC", pc & 0xffc, 0x8);

    /* BREAK in the delay slot of a taken branch stops at the target. */
    reset(0);
    instruction(0, 0x10000006); /* BEQ zero, zero, +6 */
    instruction(4, 0x0000000d); /* BREAK */
    cxd4DoRspCycles(100);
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
    cxd4DoRspCycles(100);
    expect("free semaphore reads 0", SR[1], 0);
    expect("the read set it", SR[2], 1);
    expect("semaphore left set", cp0[7], 1);
    expect("acquire does not stop the task", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);
    reset(0);
    instruction(0, 0x40013800);  /* MFC0 at, SP_SEMAPHORE */
    instruction(4, 0x40803800);  /* MTC0 zero, SP_SEMAPHORE */
    instruction(8, 0x0000000d);
    cxd4DoRspCycles(100);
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
    cxd4DoRspCycles(100);
    expect("held semaphore yields", cp0[4], 0);
    expect("yield before the critical section", SR[2], 0);
    expect("yield PC in the spin loop", (pc & 0xffc) < 0xc, 1);
    cp0[7] = 0; /* the CPU releases the lock */
    cxd4DoRspCycles(100);
    expect("acquired after release", SR[2], 1);
    expect("lock held by the task", cp0[7], 1);
    expect("finished", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);
    return 0;
}
