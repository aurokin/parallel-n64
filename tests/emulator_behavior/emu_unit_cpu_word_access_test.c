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

/* The cartridge's save range answers a read only at its first word, and only
 * for a FlashRAM. Any other read gave what an earlier one had left on the
 * host's stack, so the same machine could go two ways. */
static int refused(enum cpu_engine e)
{
   enum { LB = 0x20, LH = 0x21, LW = 0x23, LD = 0x37 };
   static const uint8_t loads[] = { LB, LH, LW, LD };
   struct mips_program p = {0};
   unsigned i;
   int ok;
   emit_li(&p, T0, 0xa4000300);
   emit_li(&p, T1, 0xdeadbeef);
   emit_li(&p, T2, 0xa8007438);
   emit(&p, mips_sw(T1, 0, T0));
   emit(&p, mips_sw(T1, 4, T0));
   for (i = 0; i < 4; i++)
   {
      emit(&p, (uint32_t)loads[i] << 26 | T0 << 21 | T3 << 16);
      emit(&p, (uint32_t)loads[i] << 26 | T2 << 21 | (S0 + i) << 16);
   }
   emit_stop(&p);
   ok = cpu_harness_run(e, p.words, p.count, 0x1000) && cpu_harness_gpr(T3) == UINT64_C(0xdeadbeefdeadbeef);
   for (i = 0; i < 4; i++)
      ok &= cpu_harness_gpr(S0 + i) == 0;
   printf("%s %-18s reads of the save range that nothing answers\n", ok ? "ok  " : "FAIL", cpu_engine_names[e]);
   return ok;
}

int main(void)
{
   int ok = run(ENGINE_PURE) & refused(ENGINE_PURE);
   ok &= run(ENGINE_CACHED) & refused(ENGINE_CACHED);
   return !ok;
}
