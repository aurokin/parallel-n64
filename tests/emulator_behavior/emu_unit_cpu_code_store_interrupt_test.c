/* Compare expires during straight-line execution. The JR then stores over
 * its already-decoded page in its slot and targets an unmapped address. */
#include <stdio.h>
#include "support/cpu_harness.h"
static int run(enum cpu_engine e)
{
   struct mips_program p={0}, h={0};
   emit(&h,mips_mfc0(S3,13));
   emit(&h,mips_mfc0(S4,14));
   emit_stop(&h);
   cpu_harness_load(0,h.words,h.count);
   cpu_harness_load(0x180,h.words,h.count);
   emit_li(&p,S0,0x80001000);
   emit_li(&p,S1,0x00400000);
   emit_li(&p,T0,0x34008001); emit(&p,mips_mtc0(T0,12));
   emit(&p,mips_mtc0(R0,9)); emit(&p,mips_addiu(T0,R0,48)); emit(&p,mips_mtc0(T0,11));
   for (int i=0;i<40;++i) emit(&p,mips_addiu(T1,T1,1));
   emit(&p,mips_jr(S1)); emit(&p,mips_sw(R0,0,S0));
   int ok=cpu_harness_run(e,p.words,p.count,0x1000);
   printf("%-18s Cause %08x EPC %08x\n",cpu_engine_names[e],(unsigned)cpu_harness_gpr(S3),(unsigned)cpu_harness_gpr(S4));
   return ok && (cpu_harness_gpr(S3)&0x807c)==0x8000 && cpu_harness_gpr(S4)==0x400000;
}

int main(void)
{
   int ok=run(ENGINE_PURE);
   ok&=run(ENGINE_CACHED);
   return !ok;
}
