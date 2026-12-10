/* The first call compiles a word comparison. The second call enters the
 * comparison directly, with equal low words and different high words. */
#include <stdio.h>
#include "support/cpu_harness.h"

static unsigned patches;

static void change_helper_operand(void)
{
   cpu_harness_write_word(0x3008, mips_mtc0(patches++ ? T1 : T2, 2));
}

/* An older lexical trace has the right source word again after A -> B -> A,
 * but its interpreted helper consults a descriptor shared by both traces. */
static int overlapping_operands(void)
{
   struct mips_program p = {0};
   const unsigned entry = 0x80003000;
   uint32_t routine[] = {0, 0, mips_mtc0(T1,2), mips_jr(RA), 0};
   cpu_harness_load(0x3000,routine,5);
   emit_li(&p,T1,0x101);
   emit_li(&p,T2,0x202);
   emit_li(&p,S0,CPU_HARNESS_HOOK);
   for (int i=0;i<3;++i) {
      emit(&p,mips_jal(i==1 ? entry+4 : entry));
      emit(&p,0);
      emit(&p,mips_mfc0(S1+i,2));
      if (i<2) emit(&p,mips_sw(R0,0,S0));
   }
   emit_stop(&p);
   cpu_harness_set_hook(change_helper_operand);
   return cpu_harness_run(ENGINE_DYNAREC,p.words,p.count,0x1000) &&
          cpu_harness_gpr(S1)==0x101 && cpu_harness_gpr(S2)==0x202 &&
          cpu_harness_gpr(S3)==0x101;
}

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
   return !(ok && cpu_harness_gpr(S1) == 2 && cpu_harness_gpr(S2) == 1 && overlapping_operands());
}
