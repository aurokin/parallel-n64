/* Count at the entry of a load/store TLB exception covers the instructions
 * before the faulting access, exactly as for BREAK, SYSCALL and the other
 * exceptions, on every engine (n64-systemtest's timing build, "Timing:
 * Exceptions" JustFire, measured LLD/LWC1/LDC1 faults two instructions apart
 * between the interpreters and the recompiler). The program zeroes Count,
 * jumps to a block, runs one NOP and the faulting instruction; the handler
 * reads Count first. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u

static uint64_t count_at_handler(enum cpu_engine e, uint32_t insn)
{
   struct mips_program p, h;
   h.count = 0;
   emit(&h, mips_mfc0(S1, 9));
   emit_stop(&h);
   cpu_harness_load(0x180, h.words, h.count);
   cpu_harness_load(0x000, h.words, h.count);    /* TLB refill vector */
   p.count = 0;
   emit(&p, mips_nop());
   emit_li(&p, T9, 0x80000000u | (CODE + 4 * 12));
   emit(&p, mips_mtc0(R0, 9));
   emit(&p, mips_jalr(RA, T9));
   emit(&p, mips_nop());
   while (p.count < 12)
      emit(&p, mips_nop());
   emit(&p, mips_nop());
   emit(&p, insn);
   emit(&p, mips_nop());
   emit_stop(&p);
   if (!cpu_harness_run(e, p.words, p.count, CODE))
      return ~0ull;
   return cpu_harness_gpr(S1);
}

int main(void)
{
   static const struct { const char *name; uint32_t insn; } faults[] = {
      { "LW from unmapped 0", 0x8C0D0000u },     /* lw t5, 0(zero) */
      { "SW to unmapped 0", 0xAC000000u },       /* sw zero, 0(zero) */
      { "LLD from unmapped 0", 0xD0000000u },    /* lld zero, 0(zero) */
      { "LWC1 from unmapped 0", 0xC4000000u },   /* lwc1 f0, 0(zero) */
      { "LDC1 from unmapped 0", 0xD4000000u },   /* ldc1 f0, 0(zero) */
   };
   enum cpu_engine e;
   size_t i;
   int failures = 0;

   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      const uint64_t reference = count_at_handler(e, 0x0000000Du);   /* BREAK */
      for (i = 0; i < sizeof(faults) / sizeof(faults[0]); ++i) {
         const uint64_t got = count_at_handler(e, faults[i].insn);
         const int ok = got == reference;
         printf("%s %-18s %s: Count %llu at the handler, BREAK %llu\n", ok ? "ok  " : "FAIL",
                cpu_engine_names[e], faults[i].name, (unsigned long long)got,
                (unsigned long long)reference);
         failures += !ok;
      }
   }
   return failures ? 1 : 0;
}
