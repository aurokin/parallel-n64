/* An interrupt enabled or raised by MTC0 Status or MTC0 Cause is taken at the
 * next instruction boundary (ares checks interrupts between instructions).
 * Outside a delay slot that is the next instruction (EPC = MTC0 + 4, BD
 * clear). In a delay slot it is after the branch: EPC = the branch target
 * (taken) or the fall-through (not taken), BD clear, and after ERET the
 * branch's path continues. Covers BEQ (taken and not), JR and BEQL, each
 * with the MTC0 in the slot writing Cause (IP0 with IE and IM0 set) or Status
 * (IE and IM0 with IP0 already pending). The handler counts entries (s7),
 * records EPC (s1) and Cause (s2), clears Cause and returns. The path not
 * taken sets t5.
 *
 * An MTC0 Count is the other way round: an interrupt found due when it
 * executes was due before it, so it is taken at the boundary before the
 * write (ares cpu/cpu.cpp instruction() takes a pending interrupt before it
 * executes anything). Compare is set to match in the straight-line code
 * ahead of the write, where no engine checks for interrupts. EPC is the
 * MTC0, or the branch with BD set when the MTC0 is in its delay slot; the
 * handler runs from its first instruction and still reads the old Count;
 * and its ERET runs the write, after which Count is the written value and
 * the branch's path continues. With interrupts disabled the write goes
 * ahead and the match it passed still raises IP7. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)
#define STATUS_BASE 0x24000000u
#define IE_IM0 0x101u
#define IE_IM7 0x8001u
#define NEW_COUNT 0x00400000u
#define CAUSE_BD 0x80000000u
#define CAUSE_IP7 0x8000u
#define CAUSE_EXCCODE 0x7Cu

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

/* The Count handler: s7 counts entries in the vector's first instruction, s1
 * is EPC, s2 Cause and s3 Count on entry. Writing Compare clears IP7; the
 * value is just behind the Count about to be written, so nothing matches
 * again. */
static void load_count_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit(&h, mips_mfc0(S3, 9));
   emit_li(&h, K0, NEW_COUNT - 0x100);
   emit(&h, mips_mtc0(K0, 11));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static void run_count(enum cpu_engine e, enum branch b, int enabled)
{
   struct mips_program p;
   const size_t target = 44, fall = 32;
   size_t br, mtc0;
   uint64_t want_epc, count_after, cause_after;
   int ok, target_path;

   p.count = 0;
   /* The harness powers on with a VI already due; let it be taken first. */
   emit(&p, mips_ori(T0, R0, 200));
   emit(&p, mips_addiu(T0, T0, -1));
   emit(&p, mips_bne(T0, R0, -2));
   emit(&p, mips_nop());
   emit_li(&p, S0, BASE + 4 * target);
   emit_li(&p, T7, NEW_COUNT);
   emit_li(&p, T0, STATUS_BASE | (enabled ? IE_IM7 : 0));
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_mfc0(T3, 9));
   emit(&p, mips_addiu(T3, T3, 8));
   emit(&p, mips_mtc0(T3, 11));                      /* matches two instructions on */
   emit(&p, mips_nop());
   emit(&p, mips_nop());
   br = emit(&p, mips_nop());
   mtc0 = emit(&p, mips_mtc0(T7, 9));
   switch (b) {
   case NO_BRANCH: break;
   case BEQ_TAKEN: p.words[br] = mips_beq(R0, R0, (int16_t)(target - br - 1)); break;
   case BEQ_NOT_TAKEN: p.words[br] = mips_bne(R0, R0, (int16_t)(target - br - 1)); break;
   case JR: p.words[br] = mips_jr(S0); break;
   case BEQL_TAKEN: p.words[br] = mips_i(0x14, R0, R0, (uint16_t)(target - br - 1)); break;
   }
   while (p.count < fall)
      emit(&p, mips_nop());
   emit(&p, mips_mfc0(T2, 9));                       /* fall-through path */
   emit(&p, mips_mfc0(T4, 13));
   emit(&p, mips_ori(T5, R0, 1));
   emit_stop(&p);
   while (p.count < target)
      emit(&p, mips_nop());
   emit(&p, mips_mfc0(T2, 9));                       /* target path */
   emit(&p, mips_mfc0(T4, 13));
   emit(&p, mips_ori(T6, R0, 1));
   emit_stop(&p);
   load_count_handler();
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s, Count in the slot: did not stop\n", cpu_engine_names[e], branch_names[b]);
      failures++;
      return;
   }
   want_epc = (uint64_t)(int64_t)(int32_t)(BASE + 4 * (uint32_t)(b == NO_BRANCH ? mtc0 : br));
   count_after = cpu_harness_gpr(T2);
   cause_after = cpu_harness_gpr(T4);
   target_path = !(b == NO_BRANCH || b == BEQ_NOT_TAKEN);
   /* Count is read at most `fall - mtc0` instructions after the write. */
   ok = (uint32_t)(count_after - NEW_COUNT) <= 2 * (uint32_t)(fall - mtc0)
      && cpu_harness_gpr(T5) == (uint64_t)!target_path && cpu_harness_gpr(T6) == (uint64_t)target_path;
   if (enabled)
      ok = ok && cpu_harness_gpr(S7) == 1 && cpu_harness_gpr(S1) == want_epc
         && (cpu_harness_gpr(S2) & (CAUSE_BD | CAUSE_IP7 | CAUSE_EXCCODE))
            == ((b == NO_BRANCH ? 0 : CAUSE_BD) | CAUSE_IP7)
         /* on entry Count has just passed Compare (t3) */
         && (uint32_t)(cpu_harness_gpr(S3) - cpu_harness_gpr(T3)) < 64
         && !(cause_after & CAUSE_IP7);
   else
      ok = ok && cpu_harness_gpr(S7) == 0 && (cause_after & CAUSE_IP7);
   printf("%s %-18s %-13s MTC0 Count, interrupts %s: %llu interrupts, EPC 0x%llx (want 0x%llx), "
          "Cause 0x%llx, Count in the handler 0x%llx (Compare 0x%llx), after the write 0x%llx, "
          "Cause 0x%llx, %s path\n",
          ok ? "ok  " : "FAIL", cpu_engine_names[e], branch_names[b], enabled ? "on" : "off",
          (unsigned long long)cpu_harness_gpr(S7), (unsigned long long)cpu_harness_gpr(S1),
          (unsigned long long)(enabled ? want_epc : 0), (unsigned long long)cpu_harness_gpr(S2),
          (unsigned long long)cpu_harness_gpr(S3), (unsigned long long)cpu_harness_gpr(T3),
          (unsigned long long)count_after, (unsigned long long)cause_after,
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
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      for (b = NO_BRANCH; b <= BEQL_TAKEN; ++b)
         run_count(e, b, 1);
      run_count(e, NO_BRANCH, 0);
   }
   return failures ? 1 : 0;
}
