/* Code and stores that meet through a TLB mapping: (1) a routine that runs
 * through kseg0 is patched by a store through a TLB virtual address mapped to
 * its frame; (2) TLB-mapped code with a branch in its last word, whose delay
 * slot is the first word of the next virtual page (mapped to a frame that is
 * not the next physical one), has that delay slot patched through kseg0
 * between two calls. Both must run the new word on the second call. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define ROUTINE 0x00004000u        /* frame of case 1 */
#define VA 0x0DEA0000u
#define F0 0x00010000u             /* even page of case 2 */
#define F1 0x00012000u             /* odd page of case 2 */
#define NEW_INSN 0x34092222u
#define OLD_INSN 0x34091111u

static int failures;

static void map(struct mips_program *p, uint32_t va, uint32_t even, uint32_t odd)
{
   emit_li(p, T0, va);
   emit(p, mips_mtc0(T0, 10));
   emit_li(p, T0, ((even >> 12) << 6) | 0x1F);
   emit(p, mips_mtc0(T0, 2));
   emit_li(p, T0, odd ? (((odd >> 12) << 6) | 0x1F) : 1);
   emit(p, mips_mtc0(T0, 3));
   emit(p, mips_mtc0(R0, 5));
   emit(p, mips_mtc0(R0, 0));
   emit(p, mips_tlbwi());
}

static void check(enum cpu_engine e, const char *name, const struct mips_program *p)
{
   const int ok = cpu_harness_run(e, p->words, p->count, CODE) && cpu_harness_gpr(T1) == 0x2222;
   printf("%s %-18s %s: t1=0x%llx\n", ok ? "ok  " : "FAIL", cpu_engine_names[e], name,
          (unsigned long long)cpu_harness_gpr(T1));
   failures += !ok;
}

int main(void)
{
   static const uint32_t routine[] = { OLD_INSN, 0x03E00008u /* jr ra */, 0 };
   /* case 2 code at the end of the even page and the start of the odd one */
   static const uint32_t last_words[] = { 0, 0x04010002u /* bgez zero, +2 */ };
   static const uint32_t next_words[] = { OLD_INSN, 0x34099999u, 0x03E00008u, 0 };
   struct mips_program a, b;
   enum cpu_engine e;

   a.count = 0;
   emit(&a, mips_nop());
   map(&a, VA, ROUTINE, 0);
   emit_li(&a, S0, 0x80000000u | ROUTINE);
   emit(&a, mips_jalr(RA, S0));
   emit(&a, mips_nop());
   emit_li(&a, A1, NEW_INSN);
   emit_li(&a, V1, VA);
   emit(&a, mips_sw(A1, 0, V1));                  /* store through the TLB */
   emit(&a, mips_jalr(RA, S0));
   emit(&a, mips_nop());
   emit_stop(&a);

   b.count = 0;
   emit(&b, mips_nop());
   map(&b, VA, F0, F1);
   emit_li(&b, S0, VA + 0x1000 - 8);
   emit(&b, mips_jalr(RA, S0));
   emit(&b, mips_nop());
   emit_li(&b, A1, NEW_INSN);
   emit_li(&b, V1, 0x80000000u | F1);
   emit(&b, mips_sw(A1, 0, V1));                  /* patch the delay slot's frame */
   emit(&b, mips_jalr(RA, S0));
   emit(&b, mips_nop());
   emit_stop(&b);

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      cpu_harness_load(ROUTINE, routine, 3);
      check(e, "TLB store into code run through kseg0", &a);
      cpu_harness_load(F0 + 0x1000 - 8, last_words, 2);
      cpu_harness_load(F1, next_words, 4);
      check(e, "kseg0 patch of a TLB page-end branch's next-page delay slot", &b);
   }
   return failures ? 1 : 0;
}
