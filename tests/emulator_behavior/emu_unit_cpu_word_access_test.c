/* The same LW/SW site first sees plain RAM, then an SP memory handler,
 * then RAM again. The LW overwrites its own base, and its result is read
 * both as a full register and as the source of the store. */
#include <stdio.h>
#include "support/cpu_harness.h"

static void copy(struct mips_program *p, uint32_t source, uint32_t destination, unsigned saved)
{
   emit_li(p, T0, source);
   emit_li(p, T1, destination);
   emit(p, mips_jal(0x80001100));
   emit(p, mips_nop());
   emit(p, mips_or(saved, T0, R0));
}

static int run(enum cpu_engine e)
{
   struct mips_program p = {0};
   const uint32_t input[] = {0x80000001, 0x12345678};
   cpu_harness_load(0x4000, input, 2);
   emit_li(&p, T0, 0xa4000300);
   emit_li(&p, T1, 0xdeadbeef);
   emit(&p, mips_sw(T1, 0, T0));
   copy(&p, 0x80004000, 0x80005000, S0);
   copy(&p, 0xa4000300, 0xa4000310, S1);
   copy(&p, 0xa4000310, 0x80005004, S2);
   copy(&p, 0xa0004004, 0xa0005008, S3);
   emit_stop(&p);
   while (p.count < 64)
      emit(&p, mips_nop());
   emit(&p, mips_lw(T0, 0, T0));
   emit(&p, mips_sw(T0, 0, T1));
   emit(&p, mips_jr(RA));
   emit(&p, mips_nop());
   int ok = cpu_harness_run(e, p.words, p.count, 0x1000)
         && cpu_harness_gpr(S0) == UINT64_C(0xffffffff80000001)
         && cpu_harness_gpr(S1) == UINT64_C(0xffffffffdeadbeef)
         && cpu_harness_gpr(S2) == cpu_harness_gpr(S1)
         && cpu_harness_gpr(S3) == input[1]
         && cpu_harness_read_word(0x5000) == input[0]
         && cpu_harness_read_word(0x5004) == 0xdeadbeef
         && cpu_harness_read_word(0x5008) == input[1];
   printf("%s %-18s switching a cached base from RAM to SP and back\n", ok ? "ok  " : "FAIL", cpu_engine_names[e]);
   return ok;
}

int main(void)
{
   int ok = run(ENGINE_PURE);
   ok &= run(ENGINE_CACHED);
   return !ok;
}
