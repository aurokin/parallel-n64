/* The CPU clears the RSP's signals for the next task while the last one ends.
 *
 * A libultra task ends with "set SIG2 (task done), BREAK". Its exception
 * handler reads SP_STATUS and takes an SP interrupt without SIG2 for a
 * breakpoint; in a game that was shipped with the debug monitor (Mischief
 * Makers) the monitor then waits for a development host for ever. A console's
 * CPU has the interrupt before a store that comes after the BREAK, so the
 * handler finds SIG2 wherever that store falls, except between the two
 * instructions.
 *
 * A scripted RSP sets SIG2 and stops at a known instruction. The program starts
 * it, runs a straight line of instructions and stores osSpTaskLoad's word to
 * SP_STATUS, alone or in the delay slot of a branch. The line's length is swept
 * so that the store passes the task's end. The handler must have run once, must
 * have found SIG2 for all lengths but the one that puts the store between the
 * two instructions, and a store after the task's end must have been made once
 * the handler was through: SIG2 is clear at the end. The branch must have been
 * taken. With interrupts disabled there is nothing to take, and
 * the store goes first, as on a console. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "main/device.h"
#include "main/main.h"
#include "plugin/plugin.h"
#include "r4300/cpu_time_model.h"
#include "r4300/interrupt.h"
#include "r4300/r4300.h"
#include "rsp/rsp_core.h"

#define HANDLER 0x180
#define RESULT 0x4000        /* interrupts taken, SP_STATUS seen by the last, its EPC */
#define TASK_END 600         /* RSP instructions: SIG2 is the last but one */
#define LOAD_WORD 0x2b00     /* clear SIG0-2, set INTR_BREAK */

static unsigned total, stopped_at_store;
static int enabled;

static void run_slice(unsigned n)
{
   const unsigned end = total + n;
   if (total < TASK_END - 1 && end >= TASK_END - 1)
      g_dev.sp.regs[SP_STATUS_REG] |= SP_STATUS_SIG2;
   if (total < TASK_END && end >= TASK_END)
   {
      g_dev.sp.regs[SP_STATUS_REG] |= SP_STATUS_HALT | SP_STATUS_BROKE;
      g_dev.r4300.mi.regs[MI_INTR_REG] |= MI_INTR_SP;
   }
   total = end;
}

static void start_task(void)
{
   g_dev.sp.timeslice = 1;
   g_dev.sp.regs[SP_STATUS_REG] = SP_STATUS_INTR_BREAK;
   g_dev.sp.mem[0xfc0 / 4] = 2;
   g_dev.r4300.mi.regs[MI_INTR_MASK_REG] = MI_INTR_SP;
   rsp.runSlice = run_slice;
   rsp.runPrivate = NULL;
   rsp.runSliceAhead = NULL;
   do_SP_Task(&g_dev.sp);
}

/* Counts, notes SP_STATUS and EPC, clears the interrupt and returns. */
static void load_handler(void)
{
   struct mips_program p;
   p.count = 0;
   emit_li(&p, K0, 0x80000000u + RESULT);
   emit(&p, mips_lw(K1, 0, K0));
   emit(&p, mips_addiu(K1, K1, 1));
   emit(&p, mips_sw(K1, 0, K0));
   emit(&p, mips_lui(K1, 0xa404));
   emit(&p, mips_lw(K1, 0x10, K1));
   emit(&p, mips_sw(K1, 4, K0));
   emit(&p, mips_mfc0(K1, 14));
   emit(&p, mips_sw(K1, 8, K0));
   emit(&p, mips_lui(K0, 0xa404));
   emit(&p, mips_addiu(K1, R0, 8));
   emit(&p, mips_sw(K1, 0x10, K0));
   emit(&p, mips_eret());
   cpu_harness_load(HANDLER, p.words, p.count);
}

enum outcome { FAILED, STORE_FIRST, HANDLER_FIRST, SIGNAL_LOST };

static enum outcome run(enum cpu_engine engine, unsigned line, int in_slot, const char *name)
{
   struct mips_program p;
   uint32_t taken, seen, epc, store;
   unsigned i;

   p.count = 0;
   total = 0;
   emit_li(&p, S0, CPU_HARNESS_HOOK);
   emit_li(&p, S1, 0xa4040000u);
   emit_li(&p, S2, LOAD_WORD);
   emit_li(&p, T0, enabled ? 0x401 : 0x400);
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_nop());
   emit(&p, mips_sw(R0, 0, S0));
   for (i = 0; i < line; ++i)
      emit(&p, mips_addiu(S3, S3, 1));
   if (in_slot)
      emit(&p, mips_beq(R0, R0, 2));
   store = 0x80001000u + 4 * (uint32_t)p.count;
   emit(&p, mips_sw(S2, 0x10, S1));
   emit(&p, mips_addiu(S4, S4, 1));          /* skipped by the branch */
   /* The task ends in any case, and so does every queued interrupt. */
   emit(&p, mips_addiu(S5, R0, 2000));
   emit(&p, mips_addiu(S5, S5, -1));
   emit(&p, mips_bne(S5, R0, -2));
   emit(&p, mips_nop());
   emit(&p, mips_lw(S6, 0x10, S1));
   emit_stop(&p);
   load_handler();
   assert(cpu_harness_run(engine, p.words, p.count, 0x1000) == 1);

   taken = cpu_harness_read_word(RESULT);
   seen = cpu_harness_read_word(RESULT + 4);
   epc = cpu_harness_read_word(RESULT + 8);
   if (taken != (enabled ? 1u : 0u) || cpu_harness_gpr(S3) != line ||
       cpu_harness_gpr(S4) != (in_slot ? 0u : 1u))
   {
      printf("FAIL %s: line %u slot %d: %u interrupts, line ran %u, after the store %u\n", name, line,
            in_slot, (unsigned)taken, (unsigned)cpu_harness_gpr(S3), (unsigned)cpu_harness_gpr(S4));
      return FAILED;
   }
   /* Taken at the store: EPC names it, or the branch whose slot it is in. */
   if (enabled && epc == (in_slot ? store - 4 : store))
      ++stopped_at_store;
   if (!enabled)
      return STORE_FIRST;
   if (!(seen & SP_STATUS_SIG2))
      return SIGNAL_LOST;
   return cpu_harness_gpr(S6) & SP_STATUS_SIG2 ? STORE_FIRST : HANDLER_FIRST;
}

int main(void)
{
   static const struct { enum cpu_engine engine; const char *name, *model; } engines[] = {
      { ENGINE_PURE, "pure", NULL }, { ENGINE_CACHED, "cached", NULL }, { ENGINE_BLOCK_JIT, "block JIT", NULL },
      { ENGINE_PURE, "pure, cost model", "1" }, { ENGINE_BLOCK_JIT, "block JIT, cost model", "1" } };
   int failures = 0;
   size_t e;

   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_claim_block_jit_variant();
   cpu_harness_set_hook(start_task);
   for (e = 0; e < sizeof(engines) / sizeof(engines[0]); ++e)
   {
      int in_slot;
      char error[160];
      cpu_time_configure(engines[e].model, error, sizeof(error));
      for (in_slot = 0; in_slot < 2; ++in_slot)
      {
         unsigned line, count[SIGNAL_LOST + 1] = { 0 };
         enabled = 1;
         stopped_at_store = 0;
         for (line = 100; line < 260; ++line)
         {
            const enum outcome outcome = run(engines[e].engine, line, in_slot, engines[e].name);
            ++count[outcome];
            if (outcome == FAILED)
               break;
         }
         printf("%s%s: store first %u, handler first %u (at the store %u), signal lost %u\n", engines[e].name,
               in_slot ? ", delay slot" : "", count[STORE_FIRST], count[HANDLER_FIRST], stopped_at_store,
               count[SIGNAL_LOST]);
         /* One length may put the store between the two instructions. Without
          * both orders the sweep has missed the task's end. */
         if (count[FAILED] || count[SIGNAL_LOST] > 1 || !count[STORE_FIRST] || !count[HANDLER_FIRST] ||
             !stopped_at_store)
            ++failures;
         enabled = 0;
         if (run(engines[e].engine, 890, in_slot, engines[e].name) == FAILED)
            ++failures;
      }
   }
   return failures ? 1 : 0;
}
