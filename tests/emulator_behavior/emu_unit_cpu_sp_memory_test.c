/* The CPU's view of SP memory: DMEM and IMEM repeat every 8 KiB up to
 * 0x04040000 (n64-systemtest "spmem: SW (out of bounds)"). */
#include <stdio.h>
#include "support/cpu_harness.h"

static int run(enum cpu_engine e)
{
   struct mips_program p = {0};

   emit_li(&p, T0, 0xa4000000);
   emit_li(&p, T1, 0xa4001000);
   emit_li(&p, T2, 0xa403e000);
   emit_li(&p, T3, 0x01234567);
   emit(&p, mips_sw(T3, 0x100, T0));
   emit(&p, mips_sw(T3, 0x100, T1));
   emit_li(&p, T4, 0x76543210);
   emit(&p, mips_sw(T4, 0x100, T2));     /* the last repeat of DMEM */
   emit(&p, mips_lw(S0, 0x100, T0));
   emit(&p, mips_lw(S1, 0x100, T1));
   emit(&p, mips_lw(S2, 0x100, T2));
   emit_stop(&p);
   int ok = cpu_harness_run(e, p.words, p.count, 0x1000)
         && cpu_harness_gpr(S0) == 0x76543210 && cpu_harness_gpr(S1) == 0x01234567 && cpu_harness_gpr(S2) == 0x76543210;
   printf("%s %-18s %08x %08x %08x\n", ok ? "ok  " : "FAIL", cpu_engine_names[e], (unsigned)cpu_harness_gpr(S0),
         (unsigned)cpu_harness_gpr(S1), (unsigned)cpu_harness_gpr(S2));
   return ok;
}

int main(void)
{
   int ok = run(ENGINE_PURE);
   ok &= run(ENGINE_CACHED);
   return !ok;
}
