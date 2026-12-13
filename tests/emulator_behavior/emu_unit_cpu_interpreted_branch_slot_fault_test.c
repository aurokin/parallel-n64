/* A TLB refill raised by a load in the delay slot of a compiled branch enters
 * the handler once, from its first instruction, even right after a branch the
 * recompiler ran through the interpreter. The recompiler interprets a branch
 * in the last word of a page (gencallinterp with dyna_interp set). That branch
 * left through jump_to into native code, which skipped the clearing of
 * dyna_interp after the call, and the flag stayed set. The next fault in a
 * native delay slot was then taken as an interpreted one: it returned to the
 * vector natively and also armed skip_jump. The vector's code up to its first
 * branch ran, then the branch's interrupt check re-entered the vector and it
 * ran again. In Conker's Bad Fur Day that cost 12 extra Count cycles before
 * the refill handler's TLBWR, so Random picked another slot.
 *
 * Layout (kseg0): a J_OUT at the end of the first page, interpreted, to a
 * third page whose compiled J has a load from an unmapped kuseg address in its
 * delay slot. The refill handler counts entries in s7 before a branch, then
 * records EPC (s1) and Cause (s2) and stops. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)
#define PAGE_END (BASE + 0xFFCu)
#define FAULT_PAGE (BASE + 0x2000u)
#define FAULT_BRANCH (FAULT_PAGE + 8u)
#define UNMAPPED 0x12340010u

static int failures;

static uint64_t se32(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }

static void check(enum cpu_engine e, const char *name, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %-18s %s: 0x%llx, want 0x%llx\n", cpu_engine_names[e], name,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

int main(void)
{
   static struct mips_program p;
   struct mips_program h;
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      h.count = 0;
      emit(&h, mips_addiu(S7, S7, 1));
      emit(&h, mips_mfc0(S1, 14));
      emit(&h, mips_beq(R0, R0, 1));
      emit(&h, mips_mfc0(S2, 13));
      emit_stop(&h);
      cpu_harness_load(0x000, h.words, h.count);
      cpu_harness_load(0x180, h.words, h.count);

      p.count = 0;
      emit_li(&p, T1, UNMAPPED);
      emit(&p, mips_j(PAGE_END));
      emit(&p, mips_nop());
      while (p.count < 0x3FF)
         emit(&p, mips_nop());
      emit(&p, mips_j(FAULT_PAGE));           /* PAGE_END: interpreted */
      emit(&p, mips_nop());                   /* its slot, on the next page */
      while (p.count < 0x800)
         emit(&p, mips_nop());
      emit(&p, mips_nop());                   /* FAULT_PAGE */
      emit(&p, mips_nop());
      emit(&p, mips_j(FAULT_PAGE + 0x100u));  /* FAULT_BRANCH: compiled */
      emit(&p, mips_lw(T0, 0, T1));           /* TLB refill in its slot */
      while (p.count < 0x840)
         emit(&p, mips_nop());
      emit_stop(&p);                          /* not reached */
      if (!cpu_harness_run(e, p.words, p.count, CODE)) {
         printf("FAIL %-18s did not stop\n", cpu_engine_names[e]);
         failures++;
         continue;
      }
      check(e, "refill handler entered once", cpu_harness_gpr(S7), 1);
      check(e, "EPC is the branch", cpu_harness_gpr(S1), se32(FAULT_BRANCH));
      check(e, "Cause: BD, TLBL", cpu_harness_gpr(S2) & 0x800000FCu, 0x80000008u);
   }
   return failures ? 1 : 0;
}
