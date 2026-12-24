/* A branch in the delay slot of a taken branch. The VR4300 has already
 * redirected its fetch to the first branch's target T, so the instruction at T
 * is the second branch's delay slot: it runs once, the second branch counts
 * its target from T, and a link register gets T + 4 (n64-systemtest and
 * dillon's cycle ROM, both recorded on consoles).
 *
 * Each pair also runs with a page boundary behind the first and behind the
 * second branch, where the cached interpreter runs the slot from another
 * block. It used to go back to the first block there and count the way back
 * as 2^30 instructions, so Count is checked too.
 *
 * An exception at T is one in the second branch's delay slot: BD is set and
 * EPC names that branch, wherever it is (Accu64 2327, on a console).
 *
 * Two jumps to the first of them are each other's slots for ever. The engine
 * must neither recurse nor stop taking interrupts.
 *
 * ERET in a slot replaces the branch as well: it goes to EPC. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"

#include "r4300/cp0.h"

#define AT_WORD(index) (base + 4u * (index))

/* The kseg0 address of word 0. */
static uint32_t base;
static int failures;

static void check(enum cpu_engine engine, const char *name, const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %s %s: %s %016llx, want %016llx\n", cpu_engine_names[engine], name, what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   }
}

/* `outer` at word 0 goes to word 8; `inner` in its slot has word 8 as its own
 * slot. Every place either could continue at leaves its own bit in S0. */
static void run(enum cpu_engine engine, const char *name, uint32_t outer, uint32_t inner,
                uint64_t trail, uint64_t link)
{
   uint32_t program[25];
   uint32_t *const words = program + 1;
   unsigned i;

   memset(program, 0, sizeof(program));
   program[0] = mips_mfc0(S2, CP0_COUNT_REG);
   words[0] = outer;
   words[1] = inner;
   for (i = 2; i < 21; ++i)
      words[i] = mips_addiu(S0, S0, 0);
   words[2] = mips_ori(S0, S0, 0x01);    /* behind the first branch's slot */
   words[7] = mips_ori(S0, S0, 0x02);    /* the second one's target, counted from its own address */
   words[8] = mips_addiu(S1, S1, 1);     /* T */
   words[9] = mips_ori(S0, S0, 0x04);    /* T + 4 */
   words[13] = mips_ori(S0, S0, 0x08);   /* the second one's target, counted from T */
   words[20] = mips_mfc0(S3, CP0_COUNT_REG);
   words[21] = mips_lui(K1, CPU_HARNESS_STOP >> 16);
   words[22] = mips_sw(R0, 0, K1);
   cpu_harness_set_gpr(T0, UINT64_C(0xFFFFFFFF00000000) | AT_WORD(8));
   cpu_harness_set_gpr(T1, UINT64_C(0xFFFFFFFF00000000) | AT_WORD(13));
   check(engine, name, "program stopped", cpu_harness_run(engine, program, 25, (base & 0x1FFFFFFF) - 4), 1);
   check(engine, name, "path", cpu_harness_gpr(S0), trail);
   check(engine, name, "runs of T", cpu_harness_gpr(S1), 1);
   check(engine, name, "RA", cpu_harness_gpr(RA), link);
   check(engine, name, "fewer than 200 Count ticks", (uint32_t)(cpu_harness_gpr(S3) - cpu_harness_gpr(S2)) < 200, 1);
}

/* SYSCALL at word 8, the slot of `inner` at word 1. */
static void run_exception(enum cpu_engine engine, const char *name, uint32_t outer, uint32_t inner)
{
   struct mips_program handler = {0};
   uint32_t words[25];

   emit(&handler, mips_mfc0(S2, CP0_CAUSE_REG));
   emit(&handler, mips_mfc0(S3, CP0_EPC_REG));
   emit_stop(&handler);
   cpu_harness_load(0x180, handler.words, handler.count);
   memset(words, 0, sizeof(words));
   words[0] = outer;
   words[1] = inner;
   words[8] = 0x0000000C;   /* SYSCALL */
   words[20] = mips_lui(K1, CPU_HARNESS_STOP >> 16);
   words[21] = mips_sw(R0, 0, K1);
   check(engine, name, "program stopped", cpu_harness_run(engine, words, 25, base & 0x1FFFFFFF), 1);
   check(engine, name, "Cause.BD and ExcCode", cpu_harness_gpr(S2) & (CP0_CAUSE_BD | CP0_CAUSE_EXCCODE_MASK),
         CP0_CAUSE_BD | CP0_CAUSE_EXCCODE_SYS);
   check(engine, name, "EPC", (uint32_t)cpu_harness_gpr(S3), AT_WORD(1));
}

/* Two jumps in a circle until the timer interrupt, whose handler stops. EPC is
 * one of the two, as an interrupt at a slot returns to the branch before it. */
static void run_circle(enum cpu_engine engine)
{
   struct mips_program p = {0}, handler = {0};
   uint32_t first;

   emit(&handler, mips_mfc0(S2, CP0_CAUSE_REG));
   emit(&handler, mips_mfc0(S3, CP0_EPC_REG));
   emit_stop(&handler);
   cpu_harness_load(0x180, handler.words, handler.count);
   emit(&p, mips_mfc0(T0, CP0_COUNT_REG));
   emit(&p, mips_addiu(T0, T0, 0x4000));
   emit(&p, mips_mtc0(T0, CP0_COMPARE_REG));
   emit_li(&p, T0, UINT32_C(0x34008001));   /* the timer's line, and IE */
   emit(&p, mips_mtc0(T0, CP0_STATUS_REG));
   first = AT_WORD((uint32_t)p.count);
   emit(&p, mips_j(first));
   emit(&p, mips_j(first));
   check(engine, "circle", "program stopped", cpu_harness_run(engine, p.words, p.count, base & 0x1FFFFFFF), 1);
   check(engine, "circle", "Cause.ExcCode", cpu_harness_gpr(S2) & CP0_CAUSE_EXCCODE_MASK, 0);
   check(engine, "circle", "EPC", ((uint32_t)cpu_harness_gpr(S3) - first) & ~UINT32_C(4), 0);
}

/* ERET in the slot of `branch` to word 8: execution goes on at EPC, word 12,
 * unless the branch is a likely one that is not taken and skips its slot: then
 * words 6 to 8 run, the last as the slot of word 7. */
static void run_eret(enum cpu_engine engine, const char *name, uint32_t branch, uint64_t trail)
{
   uint32_t words[25];

   memset(words, 0, sizeof(words));
   words[0] = mips_lui(T0, (uint16_t)(AT_WORD(12) >> 16));
   words[1] = mips_ori(T0, T0, (uint16_t)AT_WORD(12));
   words[2] = mips_mtc0(T0, CP0_EPC_REG);
   words[4] = branch;
   words[5] = mips_eret();
   words[6] = mips_ori(S0, S0, 0x01);
   words[7] = mips_beq(R0, R0, 12);
   words[8] = mips_ori(S0, S0, 0x02);
   words[9] = mips_beq(R0, R0, 10);
   words[12] = mips_ori(S0, S0, 0x04);
   words[13] = mips_beq(R0, R0, 6);
   words[20] = mips_lui(K1, CPU_HARNESS_STOP >> 16);
   words[21] = mips_sw(R0, 0, K1);
   check(engine, name, "program stopped", cpu_harness_run(engine, words, 25, base & 0x1FFFFFFF), 1);
   check(engine, name, "path", cpu_harness_gpr(S0), trail);
}

int main(void)
{
   static const uint32_t bases[] = { 0x80001000, 0x80001FFC, 0x80001FF8 };
   enum cpu_engine e;
   unsigned i;

   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   for (i = 0; i < 3; ++i)
   {
      uint64_t link;
      base = bases[i];
      link = UINT64_C(0xFFFFFFFF00000000) | AT_WORD(9);
      run(e, "BEQ, BEQ", mips_beq(R0, R0, 7), mips_beq(R0, R0, 5), 0x08, 0);
      run(e, "BEQ, BGEZAL", mips_beq(R0, R0, 7), mips_bgezal(R0, 5), 0x08, link);
      run(e, "J, JAL", mips_j(AT_WORD(8)), mips_jal(AT_WORD(13)), 0x08, link);
      run(e, "JR, JR", mips_jr(T0), mips_jr(T1), 0x08, 0);
      run(e, "BEQ, BNE not taken", mips_beq(R0, R0, 7), mips_bne(R0, R0, 5), 0x0C, 0);
      run_exception(e, "BEQ, BEQ, SYSCALL", mips_beq(R0, R0, 7), mips_beq(R0, R0, 5));
      run_exception(e, "J, JAL, SYSCALL", mips_j(AT_WORD(8)), mips_jal(AT_WORD(13)));
      run_circle(e);
      run_eret(e, "BEQ, ERET", mips_beq(R0, R0, 3), 0x04);
      run_eret(e, "BNE not taken, ERET", mips_bne(R0, R0, 3), 0x04);
      run_eret(e, "BNEL not taken, ERET", mips_i(0x15, R0, R0, 3), 0x03);
      run_eret(e, "J, ERET", mips_j(AT_WORD(8)), 0x04);
   }
   if (!failures)
      printf("ok branches in the slot of a taken branch\n");
   return failures != 0;
}
