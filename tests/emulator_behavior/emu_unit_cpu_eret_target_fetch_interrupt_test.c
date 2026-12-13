/* An interrupt that ERET unmasks is taken before the instruction at EPC is
 * fetched. With EPC on a page the TLB does not map, the interrupt comes first,
 * with EPC unchanged, and the TLB refill only after the handler returns there.
 * The pure interpreter sets PC to EPC, checks interrupts, then fetches (ares
 * CPU::instruction tests for interrupts before it fetches). The recompiler
 * runs ERET through the interpreter, whose jump_to translated EPC at once and
 * took the refill first. A refill handler that evicts the page of a branch
 * whose delay slot missed returns to exactly such a page (Conker's Bad Fur Day
 * does). Hardware order is not measured yet; this pins the reference model's.
 *
 * The program sets EXL with IE and IM0, raises Cause.IP0 (masked by EXL), puts
 * an unmapped kuseg address in EPC and runs ERET. Both vectors record the
 * first exception (entries in s7, EPC in s1, Cause in s2) and stop. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define TARGET 0x12340000u          /* kuseg, no TLB entry covers it */
#define STATUS_BASE 0x24000000u     /* CU0 | FR: the harness's power-on value */

static int failures;

static void load_handlers(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit_stop(&h);
   cpu_harness_load(0x000, h.words, h.count);
   cpu_harness_load(0x180, h.words, h.count);
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      struct mips_program p;
      uint32_t cause;
      p.count = 0;
      emit(&p, mips_nop());
      emit_li(&p, T0, STATUS_BASE | 0x103);   /* IM0, EXL, IE */
      emit(&p, mips_mtc0(T0, 12));
      emit_li(&p, T1, 0x100);                 /* Cause.IP0, masked by EXL */
      emit(&p, mips_mtc0(T1, 13));
      emit_li(&p, T2, TARGET);
      emit(&p, mips_mtc0(T2, 14));            /* EPC */
      emit(&p, mips_nop());
      emit(&p, mips_eret());
      emit_stop(&p);
      load_handlers();
      if (!cpu_harness_run(e, p.words, p.count, CODE)) {
         printf("FAIL %-18s did not stop\n", cpu_engine_names[e]);
         failures++;
         continue;
      }
      cause = (uint32_t)cpu_harness_gpr(S2);
      if (cpu_harness_gpr(S7) != 1 || cpu_harness_gpr(S1) != TARGET
            || (cause & 0x7C) != 0 || !(cause & 0x100) || (cause & 0x80000000u)) {
         printf("FAIL %-18s first exception: entries %llu, EPC 0x%llx, Cause 0x%08x;"
                " want 1, 0x%08x, an interrupt (ExcCode 0, IP0, no BD)\n",
                cpu_engine_names[e], (unsigned long long)cpu_harness_gpr(S7),
                (unsigned long long)cpu_harness_gpr(S1), cause, TARGET);
         failures++;
      } else
         printf("ok   %-18s interrupt before the fetch refill at EPC\n", cpu_engine_names[e]);
   }
   return failures ? 1 : 0;
}
