/* Two ways a program led the cached interpreter out of its tables. A branch in
 * the delay slot of a branch can leave the page; the outer branch's target was
 * then looked up in the page the inner one went to, and the engine ran whatever
 * was in memory there. And a store in the last page of the address space, as
 * one through a null pointer less a few bytes, never ended: the search for
 * code in the range it writes went round all 4 GB. The pure interpreter had
 * neither and gives the expected result. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)

int main(void)
{
   enum cpu_engine e;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      struct mips_program p = {0}, handler = {0};
      int ok;

      printf("%s, branch in a delay slot leaves the page: ", cpu_engine_names[e]);
      emit(&p, mips_beq(R0, R0, 3));               /* to word 4 */
      emit(&p, mips_j(BASE + 0x10000));
      emit(&p, mips_addiu(S0, S0, 1));             /* not reached */
      emit(&p, mips_addiu(S1, S1, 1));             /* nor this */
      emit(&p, mips_addiu(S2, S2, 1));             /* the inner branch's slot */
      emit(&p, mips_addiu(S1, S1, 1));
      emit_stop(&handler);
      cpu_harness_load(CODE + 0x10000, handler.words, handler.count);
      ok = cpu_harness_run(e, p.words, p.count, CODE) == 1 && cpu_harness_gpr(S0) == 0
         && cpu_harness_gpr(S1) == 0 && cpu_harness_gpr(S2) == 1;
      printf("%s\n", ok ? "ok" : "FAIL");
      failures += !ok;

      printf("%s, store at the end of the address space: ", cpu_engine_names[e]);
      p.count = handler.count = 0;
      emit(&p, mips_sw(R0, -8, R0));
      emit(&p, mips_nop());
      emit(&handler, mips_addiu(S3, S3, 1));
      emit_stop(&handler);
      cpu_harness_load(0x000, handler.words, handler.count);   /* TLB refill */
      ok = cpu_harness_run(e, p.words, p.count, CODE) == 1 && cpu_harness_gpr(S3) == 1;
      printf("%s\n", ok ? "ok" : "FAIL");
      failures += !ok;
   }
   return failures != 0;
}
