/* ADD, ADDI, SUB, DADD, DADDI and DSUB raise Integer Overflow (ExcCode 12)
 * when the signed result does not fit, leave the destination unchanged, trap
 * even when the destination is r0, and in a delay slot set BD with EPC = the
 * branch (n64-systemtest overflow_exception/mod.rs; ares). Results that fit
 * are written as before, and not at all into r0. Registers the code modified
 * just before the instruction (a 32-bit and a 64-bit value a block engine
 * may still hold in host registers) survive the trap and the return. The
 * handler counts entries in s7, records EPC in s1 and Cause in s2, and
 * returns past the faulting instruction. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)
#define UNCHANGED 0xBADDECAFull

struct overflow_case {
   const char *name;
   uint32_t insn;          /* operands a0, a1; destination v0 (or r0) */
   uint64_t a0, a1;
   int traps;
   uint64_t v0;
};

static uint64_t se32(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }

static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit(&h, mips_i(0x01, S2, 0x00, 3));     /* bltz s2 (BD) -> +3 */
   emit(&h, mips_addiu(K0, S1, 4));
   emit(&h, mips_mtc0(K0, 14));
   emit(&h, mips_eret());
   emit(&h, mips_addiu(K0, S1, 8));
   emit(&h, mips_mtc0(K0, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static int run_case(enum cpu_engine e, const struct overflow_case *c, int delay_slot)
{
   struct mips_program p;
   size_t at;
   uint64_t want_epc;
   int bad = 0;

   p.count = 0;
   emit(&p, mips_nop());
   emit(&p, mips_addiu(T4, R0, 0x1234));          /* dirty 32-bit value */
   emit(&p, mips_r(A0, A0, T5, 0, 0x2D));         /* daddu t5, a0, a0: dirty 64-bit value */
   if (delay_slot == 0) {
      at = emit(&p, c->insn);
      want_epc = se32(BASE + 4 * (uint32_t)at);
   } else {
      /* taken: beq zero, zero over one word; not taken: bne zero, zero */
      at = emit(&p, delay_slot > 0 ? mips_beq(R0, R0, 2) : mips_bne(R0, R0, 2));
      emit(&p, c->insn);
      emit(&p, mips_nop());
      want_epc = se32(BASE + 4 * (uint32_t)at);
   }
   emit(&p, mips_nop());
   emit_stop(&p);
   load_handler();
   cpu_harness_set_gpr(A0, c->a0);
   cpu_harness_set_gpr(A1, c->a1);
   cpu_harness_set_gpr(V0, UNCHANGED);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], c->name);
      return 1;
   }
   if (cpu_harness_gpr(S7) != (uint64_t)c->traps)
      bad = printf("FAIL %-18s %s%s: %llu exceptions, want %d\n", cpu_engine_names[e], c->name,
                    delay_slot ? (delay_slot > 0 ? " (delay slot, taken)" : " (delay slot, not taken)") : "",
                    (unsigned long long)cpu_harness_gpr(S7), c->traps);
   else if (c->traps && ((cpu_harness_gpr(S2) & 0xFFFFFFFFu) != (delay_slot ? 0x80000030u : 0x30u)
                         || cpu_harness_gpr(S1) != want_epc))
      bad = printf("FAIL %-18s %s: Cause 0x%llx EPC 0x%llx\n", cpu_engine_names[e], c->name,
                   (unsigned long long)cpu_harness_gpr(S2), (unsigned long long)cpu_harness_gpr(S1));
   else if (cpu_harness_gpr(V0) != c->v0)
      bad = printf("FAIL %-18s %s: v0=0x%llx want 0x%llx\n", cpu_engine_names[e], c->name,
                   (unsigned long long)cpu_harness_gpr(V0), (unsigned long long)c->v0);
   else if (cpu_harness_gpr(R0) != 0)
      bad = printf("FAIL %-18s %s: r0 written\n", cpu_engine_names[e], c->name);
   else if (cpu_harness_gpr(T4) != 0x1234 || cpu_harness_gpr(T5) != c->a0 + c->a0)
      bad = printf("FAIL %-18s %s: t4=0x%llx t5=0x%llx lost across the instruction\n", cpu_engine_names[e],
                   c->name, (unsigned long long)cpu_harness_gpr(T4), (unsigned long long)cpu_harness_gpr(T5));
   return bad != 0;
}

int main(void)
{
   const struct overflow_case cases[] = {
      { "ADD overflow, positive", mips_add(V0, A0, A1), 0x7FFFFFFF, 0x7FFFFFFF, 1, UNCHANGED },
      { "ADD overflow, negative", mips_add(V0, A0, A1), se32(0x80000000u), se32(0xFFFFFFFFu), 1, UNCHANGED },
      { "ADD overflow into r0", mips_add(R0, A0, A1), 0x7FFFFFFF, 1, 1, UNCHANGED },
      { "ADD in range", mips_add(V0, A0, A1), 0x7FFFFFFE, 1, 0, 0x7FFFFFFF },
      { "ADD in range into r0", mips_add(R0, A0, A1), 0x7FFFFFFE, 1, 0, UNCHANGED },
      { "ADD overflow, v0 not sign-extended", mips_add(V0, A0, A1), 0x40000000, 0x40000000, 1, UNCHANGED },
      { "SUB overflow", mips_sub(V0, A0, A1), se32(0x80000000u), 1, 1, UNCHANGED },
      { "SUB overflow into r0", mips_sub(R0, A0, A1), se32(0x80000000u), 1, 1, UNCHANGED },
      { "SUB in range", mips_sub(V0, A0, A1), 5, 7, 0, se32(0xFFFFFFFEu) },
      { "DADD overflow", mips_dadd(V0, A0, A1), 0x7FFFFFFFFFFFFFFFull, 1, 1, UNCHANGED },
      { "DADD in range", mips_dadd(V0, A0, A1), 0x7FFFFFFF, 1, 0, 0x80000000ull },
      { "DSUB overflow", mips_dsub(V0, A0, A1), 0x8000000000000000ull, 1, 1, UNCHANGED },
      { "DSUB in range", mips_dsub(V0, A0, A1), 0, 1, 0, ~0ull },
      { "ADDI overflow", mips_addi(V0, A0, 1), 0x7FFFFFFF, 0, 1, UNCHANGED },
      { "ADDI overflow into r0", mips_addi(R0, A0, -1), se32(0x80000000u), 0, 1, UNCHANGED },
      { "ADDI in range", mips_addi(V0, A0, -1), 0, 0, 0, ~0ull },
      { "ADDI in range into r0", mips_addi(R0, A0, 5), 1, 0, 0, UNCHANGED },
      { "DADDI overflow", mips_daddi(V0, A0, 1), 0x7FFFFFFFFFFFFFFFull, 0, 1, UNCHANGED },
      { "DADDI in range", mips_daddi(V0, A0, 1), 0x7FFFFFFF, 0, 0, 0x80000000ull },
      { "DADDI in range into r0", mips_daddi(R0, A0, 1), 0x7FFFFFFF, 0, 0, UNCHANGED },
      { "DSUB in range into r0", mips_dsub(R0, A0, A1), 9, 1, 0, UNCHANGED },
   };
   enum cpu_engine e;
   size_t i;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e) {
      int bad = 0;
      for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
         bad += run_case(e, &cases[i], 0);
      bad += run_case(e, &cases[0], 1);
      bad += run_case(e, &cases[0], -1);
      printf("%s %s: %d failing cases\n", bad ? "FAIL" : "ok  ", cpu_engine_names[e], bad);
      failures += bad;
   }
   return failures ? 1 : 0;
}
