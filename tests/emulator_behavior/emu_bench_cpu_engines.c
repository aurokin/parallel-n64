/* Times the CPU engines on one integer workload: a loop of loads, stores,
 * arithmetic, a call and two branches, about 24 instructions an iteration.
 * Not a test and not a game: it says how the engines compare on the code
 * the block JIT runs inline, nothing about a frame.
 *
 *   emu_bench_cpu_engines [iterations] [direct|mapped|goldeneye]
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string.h>

#include "support/cpu_harness.h"

#include "r4300/bjit/bjit.h"
#include "r4300/cp0.h"

static struct mips_program p;
static void prepare_cart(void)
{
   cpu_harness_goldeneye(0x45, 0x7f000000, p.words, p.count);
}

static double now(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
   static const enum cpu_engine engines[] = { ENGINE_PURE, ENGINE_CACHED, ENGINE_DYNAREC, ENGINE_BLOCK_JIT };
   const uint32_t iterations = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 1000000;
   struct mips_program setup = { { 0 }, 0 };
   const char *mode = argc > 2 ? argv[2] : "direct";
   uint32_t pc = 0x80001000;
   size_t outer, call, skip_branch, function;
   uint64_t reference = 0;
   unsigned e;

   if (!strcmp(mode, "mapped"))
   {
      pc = 0x00800000;
      emit_li(&setup, K0, pc);
      emit(&setup, mips_mtc0(K0, CP0_ENTRYHI_REG));
      emit_li(&setup, K0, (1 << 6) | 7);
      emit(&setup, mips_mtc0(K0, CP0_ENTRYLO0_REG));
      emit(&setup, mips_mtc0(K0, CP0_ENTRYLO1_REG));
      emit(&setup, mips_mtc0(R0, CP0_PAGEMASK_REG));
      emit(&setup, mips_mtc0(R0, CP0_INDEX_REG));
      emit(&setup, mips_tlbwi());
   }
   else if (!strcmp(mode, "goldeneye"))
   {
      pc = 0x7f000000;
      cpu_harness_set_prepare_hook(prepare_cart);
   }
   else if (strcmp(mode, "direct"))
      return 2;
   emit_li(&setup, K0, pc);
   emit(&setup, mips_jr(K0));
   emit(&setup, mips_nop());

   emit_li(&p, S0, UINT32_C(0x80100000));
   emit_li(&p, S1, iterations);
   outer = p.count;
   emit(&p, mips_lw(T0, 0, S0));
   emit(&p, mips_addiu(T0, T0, 1));
   emit(&p, mips_sw(T0, 0, S0));
   emit(&p, mips_lw(T1, 4, S0));
   emit(&p, mips_r(T1, T0, T1, 0, 0x21));          /* addu t1, t1, t0 */
   emit(&p, mips_sw(T1, 4, S0));
   emit(&p, mips_r(0, T0, T2, 2, 0x00));           /* sll t2, t0, 2 */
   emit(&p, mips_i(0x0C, T2, T2, 0x0FFC));         /* andi */
   emit(&p, mips_r(S0, T2, T3, 0, 0x21));          /* addu t3, s0, t2 */
   emit(&p, mips_i(0x24, T3, T4, 16));             /* lbu t4, 16(t3) */
   emit(&p, mips_r(T4, T1, T4, 0, 0x26));          /* xor */
   emit(&p, mips_sb(T4, 16, T3));
   call = emit(&p, 0);                             /* jal function */
   emit(&p, mips_or(A0, T0, R0));
   emit(&p, mips_r(T0, T1, T5, 0, 0x2A));          /* slt t5, t0, t1 */
   skip_branch = emit(&p, 0);                      /* beq t5, zero, skip */
   emit(&p, mips_nop());
   emit(&p, mips_addiu(T6, T6, 3));
   p.words[skip_branch] = mips_beq(T5, R0, (int16_t)(p.count - skip_branch - 1));
   emit(&p, mips_addiu(S1, S1, -1));
   emit(&p, mips_bne(S1, R0, (int16_t)((int)outer - (int)p.count - 1)));
   emit(&p, mips_r(V0, T6, V1, 0, 0x21));          /* addu v1, v0, t6 */
   emit_stop(&p);
   function = p.count;
   emit(&p, mips_r(A0, T1, V0, 0, 0x21));          /* addu v0, a0, t1 */
   emit(&p, mips_r(0, V0, V0, 1, 0x02));           /* srl v0, v0, 1 */
   emit(&p, mips_jr(RA));
   emit(&p, mips_or(A1, V0, R0));
   p.words[call] = mips_jal(pc + 4 * (uint32_t)function);

   for (e = 0; e < sizeof(engines) / sizeof(engines[0]); ++e)
   {
      const double start = now();
      double seconds;
      uint64_t result;
      cpu_harness_load(0x1000, p.words, p.count);
      if (!cpu_harness_run(engines[e], setup.words, setup.count, 0x4000))
      {
         printf("%-20s did not stop\n", cpu_engine_names[engines[e]]);
         return 1;
      }
      seconds = now() - start;
      result = cpu_harness_gpr(V1) ^ (cpu_harness_gpr(T1) << 1) ^ cpu_harness_read_word(0x100004);
      if (e == 0)
         reference = result;
      printf("%-20s %7.1f MIPS%s\n", cpu_engine_names[engines[e]],
            24.0 * iterations / seconds * 1e-6, result == reference ? "" : "  (RESULT DIFFERS)");
      if (result != reference)
         return 1;
   }
   return 0;
}
