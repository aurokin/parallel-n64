/* A branch in the last word of a TLB-mapped page whose delay slot lies in an
 * unmapped (invalid) page takes exactly one TLBL exception with BD set, EPC =
 * the branch and BadVAddr = the slot, and the handler runs once from its
 * first instruction (n64-systemtest tlb/exceptions.rs "Execute mapped branch
 * with has a non-mapped delay slot"; the handler there returns 4 instructions
 * before EPC). The block engines fetch such a slot in FIN_BLOCK. The branch
 * is entered right after its page is compiled, where the recompiler runs the
 * first instruction through the interpreter. The handler counts its entries
 * in s7 with its first instruction and returns to EPC - 16. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define VA 0x12344000u
#define FAULT (VA + 0x1000u)
#define FRAME 0x00200000u

static int failures;

static void check(enum cpu_engine e, const char *name, unsigned reg, uint64_t want)
{
   uint64_t got = cpu_harness_gpr(reg);
   if (got != want) {
      printf("FAIL %-18s %s: r%u=0x%llx want 0x%llx\n", cpu_engine_names[e], name, reg,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

static uint64_t se32(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }

int main(void)
{
   struct mips_program p, h;
   enum cpu_engine e;
   /* The routine at FAULT - 24 .. FAULT - 4 (as in systemtest): returning to
    * EPC - 16 = FAULT - 20 adds 2 + 4 to v0 and returns through a0. */
   const uint32_t routine[] = { mips_addiu(V0, V0, 1), mips_addiu(V0, V0, 2),
      mips_addiu(V0, V0, 4), mips_jr(A0), mips_nop(), mips_jalr(A2, V1) };

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      h.count = 0;
      emit(&h, mips_addiu(S7, S7, 1));   /* entries */
      emit(&h, mips_mfc0(S1, 14));
      emit(&h, mips_mfc0(S2, 13));
      emit(&h, mips_mfc0(S3, 8));
      emit(&h, mips_addiu(K0, S1, -16));
      emit(&h, mips_mtc0(K0, 14));
      emit(&h, mips_nop());
      emit(&h, mips_nop());
      emit(&h, mips_eret());
      cpu_harness_load(0x180, h.words, h.count);
      cpu_harness_load(0x000, h.words, h.count);
      cpu_harness_load(FRAME + 0x1000 - 24, routine, 6);

      p.count = 0;
      emit(&p, mips_nop());
      emit_li(&p, T0, VA);
      emit(&p, mips_mtc0(T0, 10));                          /* EntryHi */
      emit_li(&p, T0, ((FRAME >> 12) << 6) | 0x1F);         /* even page: G V D, cached */
      emit(&p, mips_mtc0(T0, 2));
      emit_li(&p, T0, 0x1);                                 /* odd page: G, invalid */
      emit(&p, mips_mtc0(T0, 3));
      emit(&p, mips_mtc0(R0, 5));
      emit(&p, mips_mtc0(R0, 0));
      emit(&p, mips_tlbwi());
      emit(&p, mips_or(V0, R0, R0));
      emit(&p, mips_or(A2, R0, R0));
      emit_li(&p, V1, FAULT - 4);
      emit(&p, mips_jalr(A0, V1));                          /* JALR a2, v1 jumps to itself */
      emit(&p, mips_nop());
      emit_stop(&p);
      if (!cpu_harness_run(e, p.words, p.count, CODE)) {
         printf("FAIL %-18s did not stop\n", cpu_engine_names[e]);
         failures++;
         continue;
      }
      check(e, "one exception", S7, 1);
      check(e, "EPC is the branch", S1, se32(FAULT - 4));
      check(e, "Cause: BD, TLBL", S2, se32(0x80000008u));
      check(e, "BadVAddr is the delay slot", S3, se32(FAULT));
      check(e, "link written", A2, FAULT + 4);
      check(e, "handler returned 4 instructions before EPC", V0, 6);
   }
   return failures ? 1 : 0;
}
