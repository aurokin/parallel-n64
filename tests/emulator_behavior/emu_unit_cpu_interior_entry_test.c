/* The first call compiles a word comparison. The second call enters the
 * comparison directly, with equal low words and different high words. */
#include <stdio.h>
#include "support/cpu_harness.h"

int main(void)
{
   const uint32_t entry = 0x80001100;
   struct mips_program p = {0};
   emit(&p, mips_jal(entry));
   emit(&p, mips_nop());
   emit(&p, mips_addiu(T1, R0, 1));
   emit(&p, mips_r(R0, T1, T1, 0, 0x3c)); /* DSLL32 */
   emit_li(&p, T3, entry + 8);
   emit(&p, mips_jalr(RA, T3));
   emit(&p, mips_nop());
   emit_stop(&p);
   while (p.count < 64)
      emit(&p, mips_nop());
   emit(&p, mips_addiu(T1, R0, 0));
   emit(&p, mips_addiu(T2, R0, 0));
   emit(&p, mips_beq(T1, T2, 2));
   emit(&p, mips_addiu(S1, S1, 1));
   emit(&p, mips_addiu(S2, S2, 1));
   emit(&p, mips_jr(RA));
   emit(&p, mips_nop());
   int ok = cpu_harness_run(ENGINE_DYNAREC, p.words, p.count, 0x1000);
   printf("delay slots %llu, unequal comparisons %llu\n",
         (unsigned long long)cpu_harness_gpr(S1), (unsigned long long)cpu_harness_gpr(S2));
   return !(ok && cpu_harness_gpr(S1) == 2 && cpu_harness_gpr(S2) == 1);
}
