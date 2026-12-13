/* An interrupt due at the end of a jump is taken before the jump's target is
 * fetched: with the target on a page the TLB does not map, the interrupt
 * comes first with EPC = the target, and the TLB refill only after the
 * handler returns there. The pure interpreter fetches the target as the next
 * instruction, after the jump's interrupt check (ares CPU::instruction tests
 * for interrupts before it fetches). The cached interpreter translated the
 * target inside the jump and took the refill first, which made Conker's Bad
 * Fur Day diverge from the interpreter. Hardware order for this boundary is
 * not measured yet; this test pins the reference model's.
 *
 * The program enables IP0 in Status, then JR to an unmapped kuseg address with
 * an MTC0 that sets Cause.IP0 in the delay slot: the interrupt becomes due
 * there and is checked at the end of the JR. Both vectors record the first
 * exception (entries in s7, EPC in s1, Cause in s2) and stop. The JR runs once
 * in the middle of a page and once in the last word of one, where the
 * recompiler runs it through the interpreter (gencallinterp) instead of its
 * own code, which checks interrupts before jump_to. */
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

static void run(enum cpu_engine e, int page_end)
{
   static struct mips_program p;
   const char *where = page_end ? "page end" : "mid page";
   uint32_t cause;
   p.count = 0;
   emit(&p, mips_nop());
   emit_li(&p, T0, STATUS_BASE | 0x101);   /* IM0, IE */
   emit(&p, mips_mtc0(T0, 12));
   emit_li(&p, T1, 0x100);                 /* Cause.IP0 */
   emit_li(&p, T2, TARGET);
   if (page_end) {
      emit(&p, mips_j(0x80000000u | (CODE + 0xFFCu)));
      emit(&p, mips_nop());
      while (p.count < 0x3FF)
         emit(&p, mips_nop());
   }
   emit(&p, mips_jr(T2));
   emit(&p, mips_mtc0(T1, 13));
   emit_stop(&p);
   load_handlers();
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], where);
      failures++;
      return;
   }
   cause = (uint32_t)cpu_harness_gpr(S2);
   if (cpu_harness_gpr(S7) != 1 || cpu_harness_gpr(S1) != TARGET
         || (cause & 0x7C) != 0 || !(cause & 0x100) || (cause & 0x80000000u)) {
      printf("FAIL %-18s %s: first exception: entries %llu, EPC 0x%llx, Cause 0x%08x;"
             " want 1, 0x%08x, an interrupt (ExcCode 0, IP0, no BD)\n",
             cpu_engine_names[e], where, (unsigned long long)cpu_harness_gpr(S7),
             (unsigned long long)cpu_harness_gpr(S1), cause, TARGET);
      failures++;
   } else
      printf("ok   %-18s %s: interrupt before the target's fetch refill\n", cpu_engine_names[e], where);
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      run(e, 0);
      run(e, 1);
   }
   return failures ? 1 : 0;
}
