/* Setting IP0/IP1 through MTC0 Cause raises an interrupt before the next
 * instruction when it is enabled in Status (IE, IM0/IM1, no EXL/ERL), as
 * unmasking a pending one through Status does; masked or with interrupts
 * disabled nothing is taken (n64-systemtest exception_instructions/mod.rs
 * "SoftwareInterrupt1/2/12 (enabled|masked|interrupts disabled)": straight-
 * line code restores Status two instructions later). The handler records
 * EPC (s1) and Cause (s2), counts entries (s7), clears Cause and returns.
 *
 * A store to MI_INTR_MASK that unmasks a waiting RCP interrupt does the same.
 * In a delay slot the interrupt comes after the branch: EPC is where the
 * branch went, so the handler's ERET does not lose it. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)
#define STATUS_BASE 0x24000000u   /* CU0 | FR: the harness's power-on value */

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

/* Status = before; Cause = cause; nop; Status = after; nop; nop. */
static void run(enum cpu_engine e, const char *name, uint32_t before, uint32_t cause, uint32_t after,
                int want_count, int fire_at)
{
   struct mips_program p;
   size_t at[2];
   p.count = 0;
   emit(&p, mips_nop());
   emit_li(&p, T0, before);
   emit_li(&p, T1, cause);
   emit_li(&p, T2, after);
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_mtc0(T1, 13));
   emit(&p, mips_nop());
   at[0] = emit(&p, mips_mtc0(T2, 12));
   emit(&p, mips_nop());
   at[1] = emit(&p, mips_nop());
   emit(&p, mips_mtc0(R0, 12));
   emit_stop(&p);
   load_handler();
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   if ((int)cpu_harness_gpr(S7) != want_count) {
      printf("FAIL %-18s %s: %llu interrupts, want %d\n", cpu_engine_names[e], name,
             (unsigned long long)cpu_harness_gpr(S7), want_count);
      failures++;
   } else if (want_count) {
      /* Taken right after the MTC0 that enabled it, hence at the word before
       * the label systemtest names (it accepts that word or the label). */
      const uint64_t epc = (uint64_t)(int64_t)(int32_t)(BASE + 4 * (uint32_t)at[fire_at] - 4);
      if (cpu_harness_gpr(S1) != epc || (cpu_harness_gpr(S2) & 0x7C) != 0
            || (cpu_harness_gpr(S2) & 0x300) != (cause & 0x300)) {
         printf("FAIL %-18s %s: EPC 0x%llx (want 0x%llx) Cause 0x%llx\n", cpu_engine_names[e], name,
                (unsigned long long)cpu_harness_gpr(S1), (unsigned long long)epc,
                (unsigned long long)cpu_harness_gpr(S2));
         failures++;
      } else
         printf("ok   %-18s %s\n", cpu_engine_names[e], name);
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

/* An SP interrupt waits, masked in the MI only; `branch` (0 for none) has the
 * store that unmasks it in its slot. */
static void run_mask_store(enum cpu_engine e, const char *name, uint32_t branch, int taken)
{
   struct mips_program h, p;
   size_t after;
   uint32_t epc;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit(&h, mips_sw(T3, 0, S0));     /* SP_STATUS: clear the interrupt */
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
   p.count = 0;
   emit_li(&p, S0, 0xa4040010u);     /* SP_STATUS */
   emit_li(&p, S3, 0xa430000cu);     /* MI_INTR_MASK */
   emit_li(&p, T0, STATUS_BASE | 0x401);
   emit(&p, mips_addiu(T1, R0, 0x10));   /* set the SP interrupt */
   emit(&p, mips_addiu(T2, R0, 0x2));    /* unmask it */
   emit(&p, mips_addiu(T3, R0, 0x8));    /* clear it */
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_sw(T1, 0, S0));
   emit(&p, mips_nop());
   if (branch) emit(&p, branch);
   emit(&p, mips_sw(T2, 0, S3));
   after = p.count;
   emit(&p, mips_addiu(S4, S4, 1));  /* the taken branch skips it */
   emit(&p, mips_nop());
   emit(&p, mips_mtc0(R0, 12));
   emit_stop(&p);
   epc = BASE + 4 * (uint32_t)(after + (taken ? 1 : 0));
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
   } else if (cpu_harness_gpr(S7) != 1 || (uint32_t)cpu_harness_gpr(S1) != epc
         || (cpu_harness_gpr(S2) & 0x8000007C) != 0 || cpu_harness_gpr(S4) != (taken ? 0 : 1)) {
      printf("FAIL %-18s %s: %llu interrupts (want 1), EPC 0x%x (want 0x%x), Cause 0x%x, skipped instruction ran %llu times\n",
             cpu_engine_names[e], name, (unsigned long long)cpu_harness_gpr(S7), (uint32_t)cpu_harness_gpr(S1), epc,
             (uint32_t)cpu_harness_gpr(S2), (unsigned long long)cpu_harness_gpr(S4));
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e) {
      run(e, "IP0 enabled", STATUS_BASE | 0x101, 0x100, STATUS_BASE, 1, 0);
      run(e, "IP1 enabled", STATUS_BASE | 0x201, 0x200, STATUS_BASE, 1, 0);
      run(e, "IP0+IP1 enabled", STATUS_BASE | 0x301, 0x300, STATUS_BASE, 1, 0);
      run(e, "IP0 masked, unmasked by Status", STATUS_BASE | 0x001, 0x100, STATUS_BASE | 0x101, 1, 1);
      run(e, "IP0 with interrupts disabled", STATUS_BASE | 0x100, 0x100, STATUS_BASE, 0, 0);
      run_mask_store(e, "MI mask store", 0, 0);
      run_mask_store(e, "MI mask store in the slot of a taken branch", mips_beq(R0, R0, 2), 1);
      run_mask_store(e, "MI mask store in the slot of a branch not taken", mips_bne(R0, R0, 2), 0);
   }
   return failures ? 1 : 0;
}
