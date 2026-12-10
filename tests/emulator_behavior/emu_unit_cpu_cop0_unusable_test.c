/* Outside kernel mode a COP0 instruction with Status.CU0 clear raises a
 * coprocessor-unusable exception naming coprocessor 0 (Cause 0x2C: ExcCode
 * 11, CE 0) at the instruction (ares cpu/interpreter-scc.cpp MFC0/MTC0/TLB*,
 * ERET; n64-systemtest privilege/mod.rs "COP0 unusable in user mode",
 * "... in supervisor mode"). The kernel program maps the user page 0x00010000
 * through the TLB to physical 0x3000 and ERETs into it with KSU user or
 * supervisor; the handler records EPC (s1) and Cause (s2), counts (s7) and
 * ends the run. With CU0 set the instruction executes. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define USER_CODE 0x00003000u

static int failures;

static void run(enum cpu_engine e, const char *name, uint32_t status, uint32_t user_op, int want_exception)
{
   struct mips_program p, u, h;
   p.count = u.count = h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit_stop(&h);
   cpu_harness_load(0x180, h.words, h.count);
   emit(&u, user_op);
   emit(&u, mips_nop());
   emit(&u, mips_addiu(S6, R0, 1));           /* reached only without the exception */
   emit(&u, mips_i(0x00, 0, 0, 0x000D));        /* BREAK: back to the handler */
   cpu_harness_load(USER_CODE, u.words, u.count);

   emit_li(&p, T0, ((USER_CODE >> 12) << 6) | (3u << 3) | 6u | 1u);   /* V, D, G */
   emit(&p, mips_mtc0(T0, 2));
   emit_li(&p, T0, 1u);
   emit(&p, mips_mtc0(T0, 3));
   emit(&p, mips_mtc0(R0, 5));
   emit_li(&p, T0, 0x00010000u);
   emit(&p, mips_mtc0(T0, 10));
   emit(&p, mips_mtc0(R0, 0));
   emit(&p, mips_tlbwi());
   emit_li(&p, T0, 0x00010000u);
   emit(&p, mips_mtc0(T0, 14));
   emit_li(&p, T0, status);
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_eret());
   emit(&p, mips_nop());
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   if (cpu_harness_gpr(S7) != 1 || cpu_harness_gpr(S1) != (want_exception ? 0x10000u : 0x1000Cu)
         || (uint32_t)cpu_harness_gpr(S2) != (want_exception ? 0x2Cu : 0x24u)) {
      printf("FAIL %-18s %s: %llu exceptions, EPC 0x%llx, Cause 0x%llx (want %s)\n", cpu_engine_names[e], name,
             (unsigned long long)cpu_harness_gpr(S7), (unsigned long long)cpu_harness_gpr(S1),
             (unsigned long long)cpu_harness_gpr(S2),
             want_exception ? "CpU 0x2C at 0x10000" : "the BREAK at 0x1000C");
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      /* FR | KSU | EXL (cleared by the ERET); CU0 clear. */
      run(e, "MFC0 in user mode", 0x04000012u, mips_mfc0(T1, 12), 1);
      run(e, "MTC0 in supervisor mode", 0x0400000Au, mips_mtc0(R0, 11), 1);
      run(e, "TLBP in user mode", 0x04000012u, 0x42000008u, 1);
      run(e, "MFC0 in user mode with CU0", 0x14000012u, mips_mfc0(T1, 12), 0);
   }
   return failures ? 1 : 0;
}
