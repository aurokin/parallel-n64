/* CXD4 runs a task with one loop and a time slice with another, compiled from
 * the same source (run_task.inc). Generated programs must leave the same state
 * under both.
 *
 * The jumps from handler to handler depend on the compiler and its options, so
 * CI also links this with the objects of the release builds: GCC for Windows,
 * run in Wine, and GCC 13 with -fPIC. With an asm goto as the jump, both
 * skipped register loads in front of the handlers. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api/m64p_plugin.h"
#include "plugin/plugin.h"
#include "rsp/rsp_state.h"

enum { CASES = 400, LENGTH = 400, HALTED = 1, SP_STATUS = 4, SP_PC = 8, REGISTERS = 18,
    TARGETS = 6, FIRST_TARGET = 25 };

/* rsp_state.c and rsp.c name them. */
rsp_plugin_functions rsp;
m64p_rom_header ROM_HEADER;
void DebugMessage(int level, const char *message, ...) { (void)level; (void)message; }
void cxd4InitiateRSP(RSP_INFO info, unsigned int *cycle_count);
unsigned int cxd4DoRspCycles(unsigned int cycles);
void cxd4_run_slice(unsigned instructions);
void cxd4_set_stall_timing(int enabled);
int cxd4GetState(struct rsp_arch_state *state);
void cxd4SetState(const struct rsp_arch_state *state);

static uint32_t rdram[0x1000 / 4], registers[REGISTERS];
static _Alignas(16) uint32_t sp_memory[0x2000 / 4];
static uint32_t seed;

struct result { struct rsp_arch_state state; uint32_t rdram[0x1000 / 4], sp_memory[0x2000 / 4], registers[REGISTERS]; };

static void nothing(void) { }
static void no_dpc_write(uint32_t reg, uint32_t value) { (void)reg; (void)value; } /* the programs have none */

static uint32_t next(uint32_t below)
{
    seed = seed * 1664525u + 1013904223u;
    return (seed >> 8) % below;
}

/* Registers FIRST_TARGET to 30 hold the addresses JR and JALR go to, spread
 * over the program. No instruction writes them. */
static uint32_t target(uint32_t which) { return (which + 1) * LENGTH / TARGETS; }

static uint32_t scalar(void)
{
    const uint32_t r = next(FIRST_TARGET + 1);
    return r == FIRST_TARGET ? 31 : r;
}

/* One instruction of any kind that does not end the task. The DMAs move 8 bytes
 * each and start at address 0, so LENGTH of them stay inside DMEM and rdram.
 * Branches may follow each other, so some are in a delay slot. All go to beyond
 * their own delay slot, so every program ends. */
static uint32_t instruction(uint32_t at)
{
    static const uint8_t special[] = { 0, 2, 3, 4, 6, 7, 32, 33, 34, 35, 36, 37, 38, 39, 42, 43 };
    static const uint8_t memory[] = { 32, 33, 35, 36, 37, 39, 40, 41, 43 };
    static const uint8_t vector[] = { 0, 1, 4, 5, 6, 7, 8, 9, 12, 13, 14, 15, 16, 17, 19, 20, 21, 29,
        32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 48, 49, 50, 51, 52, 53, 54, 55 };
    const uint32_t rs = scalar() << 21, rt = scalar() << 16, rd = scalar() << 11, any = next(0x10000);
    const uint32_t vt = next(32) << 16, vd = next(32) << 11;
    uint32_t i;

    switch (next(11)) {
    case 0: return rs | rt | rd | next(32) << 6 | special[next(sizeof special)];
    case 1: return (8 + next(8)) << 26 | rs | rt | any; /* ADDI to LUI */
    case 2: return (uint32_t)memory[next(sizeof memory)] << 26 | rs | rt | any;
    case 3: return (next(2) ? 50u : 58u) << 26 | rs | vt | next(12) << 11 | next(0x800); /* LWC2, SWC2 */
    case 4: return 18u << 26 | next(4) * 2 << 21 | rt | vd | next(16) << 7;             /* MFC2, CFC2, MTC2, CTC2 */
    case 5: return 18u << 26 | 1u << 25 | next(16) << 21 | vt | vd | next(32) << 6 | vector[next(sizeof vector)];
    case 6:
        if (next(2))
            return 16u << 26 | rt;                             /* MFC0 SP_MEM_ADDR */
        return 16u << 26 | 4u << 21 | (2 + next(2)) << 11;     /* MTC0 r0, SP_RD_LEN or SP_WR_LEN */
    case 7: return (4 + next(4)) << 26 | rs | rt | (1 + next(6));                        /* BEQ to BGTZ, forward */
    case 8: return 1u << 26 | rs | (next(2) | next(2) << 4) << 16 | (1 + next(6));       /* BLTZ, BGEZ and their AL forms */
    case 9: return (2 + next(2)) << 26 | (at + 2 + next(6));                             /* J, JAL, forward */
    default:
        for (i = 0; i < TARGETS - 1 && target(i) < at + 2; i++) { }
        if (target(i) < at + 2)
            return 0;
        return (FIRST_TARGET + i) << 21 | (next(2) ? rd | 9 : 8);                        /* JALR, JR */
    }
}

static void run(const uint32_t *memory, const struct rsp_arch_state *start, unsigned slice, struct result *out)
{
    unsigned turns = 0, i;

    for (i = 0; i < sizeof rdram / 4; i++)
        rdram[i] = i * 0x9e3779b9u;
    memcpy(sp_memory, memory, sizeof sp_memory);
    memset(registers, 0, sizeof registers);
    registers[SP_PC] = 0x04001000;
    cxd4SetState(start);
    while (!(registers[SP_STATUS] & HALTED) && turns++ < 10 * LENGTH) {
        if (slice)
            cxd4_run_slice(slice);
        else
            cxd4DoRspCycles(1 << 20);
    }
    memset(out, 0, sizeof *out);
    cxd4GetState(&out->state);
    memcpy(out->rdram, rdram, sizeof rdram);
    memcpy(out->sp_memory, sp_memory, sizeof sp_memory);
    memcpy(out->registers, registers, sizeof registers);
}

static int same(const struct result *a, const struct result *b)
{
    return !memcmp(a->state.sr, b->state.sr, sizeof a->state.sr) && !memcmp(a->state.vr, b->state.vr, sizeof a->state.vr)
        && !memcmp(a->state.acc, b->state.acc, sizeof a->state.acc) && a->state.vco == b->state.vco
        && a->state.vcc == b->state.vcc && a->state.vce == b->state.vce
        && a->state.div_in == b->state.div_in && a->state.div_out == b->state.div_out && a->state.dp == b->state.dp
        && a->state.pending_branch == b->state.pending_branch
        && !memcmp(a->rdram, b->rdram, sizeof a->rdram) && !memcmp(a->sp_memory, b->sp_memory, sizeof a->sp_memory) && !memcmp(a->registers, b->registers, sizeof a->registers);
}

int main(void)
{
    static uint32_t memory[0x2000 / 4];
    static struct result task, sliced;
    RSP_INFO info;
    uint32_t **const slot[REGISTERS] = { &info.SP_MEM_ADDR_REG, &info.SP_DRAM_ADDR_REG, &info.SP_RD_LEN_REG,
        &info.SP_WR_LEN_REG, &info.SP_STATUS_REG, &info.SP_DMA_FULL_REG, &info.SP_DMA_BUSY_REG, &info.SP_SEMAPHORE_REG,
        &info.SP_PC_REG, &info.MI_INTR_REG, &info.DPC_START_REG, &info.DPC_END_REG, &info.DPC_CURRENT_REG,
        &info.DPC_STATUS_REG, &info.DPC_CLOCK_REG, &info.DPC_BUFBUSY_REG, &info.DPC_PIPEBUSY_REG, &info.DPC_TMEM_REG };
    unsigned i, n, failures = 0;

    memset(&info, 0, sizeof info);
    info.RDRAM = (unsigned char *)rdram;
    info.DMEM = (unsigned char *)sp_memory;
    info.IMEM = info.DMEM + 0x1000;
    for (i = 0; i < REGISTERS; i++)
        *slot[i] = &registers[i];
    info.CheckInterrupts = nothing;
    info.WriteDpc = no_dpc_write;
    cxd4InitiateRSP(info, NULL);
    cxd4_set_stall_timing(0);

    for (n = 1; n <= CASES; n++) {
        struct rsp_arch_state start;
        uint32_t *const program = memory + 0x1000 / 4;

        seed = n;
        rsp_state_power_on(&start);
        for (i = 1; i < 32; i++)
            start.sr[i] = next(0x10000) << 16 | next(0x10000);
        for (i = 0; i < TARGETS; i++)
            start.sr[FIRST_TARGET + i] = target(i) * 4;
        for (i = 0; i < 0x1000 / 4; i++) {
            memory[i] = next(0x10000) << 16 | next(0x10000);
            program[i] = 13; /* BREAK */
        }
        for (i = 0; i < LENGTH; i++)
            program[i] = instruction(i);
        run(memory, &start, 0, &task);
        run(memory, &start, 1 + n % 13, &sliced);
        if (!(task.registers[SP_STATUS] & HALTED) || !same(&task, &sliced)) {
            fprintf(stderr, "case %u: a task and slices of %u end differently (status %x and %x, PC %x and %x)\n", n, 1 + n % 13,
                (unsigned)task.registers[SP_STATUS], (unsigned)sliced.registers[SP_STATUS],
                (unsigned)task.registers[SP_PC], (unsigned)sliced.registers[SP_PC]);
            failures++;
        }
    }
    printf("%u of %u programs end differently\n", failures, (unsigned)CASES);
    return failures != 0;
}
