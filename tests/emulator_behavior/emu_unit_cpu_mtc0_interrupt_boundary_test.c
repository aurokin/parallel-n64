/* An interrupt enabled or raised by MTC0 Status or MTC0 Cause is taken at the
 * next instruction boundary (ares checks interrupts between instructions).
 * Outside a delay slot that is the next instruction (EPC = MTC0 + 4, BD
 * clear). In a delay slot it is after the branch: EPC = the branch target
 * (taken) or the fall-through (not taken), BD clear, and after ERET the
 * branch's path continues. Covers BEQ (taken and not), JR and BEQL, each
 * with the MTC0 in the slot writing Cause (IP0 with IE and IM0 set) or Status
 * (IE and IM0 with IP0 already pending). The handler counts entries (s7),
 * records EPC (s1) and Cause (s2), clears Cause and returns. The path not
 * taken sets t5. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)
#define STATUS_BASE 0x24000000u
#define IE_IM0 0x101u

enum branch { NO_BRANCH, BEQ_TAKEN, BEQ_NOT_TAKEN, JR, BEQL_TAKEN };
static const char *const branch_names[] = { "no branch", "BEQ taken", "BEQ not taken", "JR", "BEQL taken" };

static int failures;

static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit(&h, mips_mtc0(R0, 13));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static void run(enum cpu_engine e, enum branch b, int write_status)
{
   struct mips_program p;
   const size_t target = 24, fall = 16;
   size_t br, mtc0;
   uint64_t want_epc;
   int ok;

   p.count = 0;
   emit(&p, mips_nop());
   emit_li(&p, S0, BASE + 4 * target);
   if (write_status) {
      emit_li(&p, T1, 0x100);                       /* IP0 pending, IE clear */
      emit(&p, mips_mtc0(T1, 13));
      emit_li(&p, T0, STATUS_BASE | IE_IM0);
   } else {
      emit_li(&p, T0, STATUS_BASE | IE_IM0);
      emit(&p, mips_mtc0(T0, 12));
      emit_li(&p, T0, 0x100);
   }
   br = emit(&p, mips_nop());
   mtc0 = emit(&p, mips_mtc0(T0, write_status ? 12 : 13));
   switch (b) {
   case NO_BRANCH: break;
   case BEQ_TAKEN: p.words[br] = mips_beq(R0, R0, (int16_t)(target - br - 1)); break;
   case BEQ_NOT_TAKEN: p.words[br] = mips_bne(R0, R0, (int16_t)(target - br - 1)); break;
   case JR: p.words[br] = mips_jr(S0); break;
   case BEQL_TAKEN: p.words[br] = mips_i(0x14, R0, R0, (uint16_t)(target - br - 1)); break;
   }
   while (p.count < fall)
      emit(&p, mips_nop());
   /* fall-through path: marks t5 unless the branch was not taken */
   emit(&p, mips_ori(T5, R0, 1));
   emit_stop(&p);
   while (p.count < target)
      emit(&p, mips_nop());
   emit(&p, mips_ori(T6, R0, 1));                    /* target path */
   emit_stop(&p);
   load_handler();
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s, %s in the slot: did not stop\n", cpu_engine_names[e], branch_names[b],
             write_status ? "Status" : "Cause");
      failures++;
      return;
   }
   if (b == NO_BRANCH)
      want_epc = BASE + 4 * (uint32_t)(mtc0 + 1);
   else if (b == BEQ_NOT_TAKEN)
      want_epc = BASE + 4 * (uint32_t)(br + 2);
   else
      want_epc = BASE + 4 * (uint32_t)target;
   want_epc = (uint64_t)(int64_t)(int32_t)want_epc;
   ok = cpu_harness_gpr(S7) == 1 && cpu_harness_gpr(S1) == want_epc
      && (cpu_harness_gpr(S2) & 0x8000007Cu) == 0
      && (b == NO_BRANCH || b == BEQ_NOT_TAKEN ? cpu_harness_gpr(T5) == 1 && cpu_harness_gpr(T6) == 0
                                               : cpu_harness_gpr(T6) == 1 && cpu_harness_gpr(T5) == 0);
   printf("%s %-18s %-13s MTC0 %-6s: %llu interrupts, EPC 0x%llx (want 0x%llx), Cause 0x%llx, %s path\n",
          ok ? "ok  " : "FAIL", cpu_engine_names[e], branch_names[b], write_status ? "Status" : "Cause",
          (unsigned long long)cpu_harness_gpr(S7), (unsigned long long)cpu_harness_gpr(S1),
          (unsigned long long)want_epc, (unsigned long long)cpu_harness_gpr(S2),
          cpu_harness_gpr(T6) ? "target" : "fall-through");
   failures += !ok;
}

int main(void)
{
   enum cpu_engine e;
   enum branch b;
   int status;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
      for (b = NO_BRANCH; b <= BEQL_TAKEN; ++b)
         for (status = 0; status < 2; ++status)
            run(e, b, status);
   return failures ? 1 : 0;
}
