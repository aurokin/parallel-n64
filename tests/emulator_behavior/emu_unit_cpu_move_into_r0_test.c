/* A move from a coprocessor into r0 still checks that the coprocessor is
 * usable; only the value is dropped (ares cpu/interpreter-fpu.cpp MFC1, DMFC1,
 * CFC1 and interpreter-scc.cpp MFC0 raise coprocessor-unusable before writing
 * rt). Kernel mode with CU1 clear: MFC1/DMFC1/CFC1 r0 raise CpU naming
 * coprocessor 1 (Cause 0x1000002C). User mode with CU0 clear (the user page
 * 0x00010000 mapped to physical 0x3000): MFC0 r0 raises CpU naming
 * coprocessor 0 (Cause 0x2C). The handler records EPC (s1) and Cause (s2),
 * counts (s7) and ends the run. r0 stays 0. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)
#define USER_CODE 0x00003000u

static int failures;

static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit_stop(&h);
   cpu_harness_load(0x180, h.words, h.count);
}

static void check(enum cpu_engine e, const char *name, uint64_t epc, uint32_t cause)
{
   if (cpu_harness_gpr(S7) != 1 || cpu_harness_gpr(S1) != epc || (uint32_t)cpu_harness_gpr(S2) != cause
         || cpu_harness_gpr(R0) != 0) {
      printf("FAIL %-18s %s: %llu exceptions, EPC 0x%llx (want 0x%llx), Cause 0x%llx (want 0x%x), r0 0x%llx\n",
             cpu_engine_names[e], name, (unsigned long long)cpu_harness_gpr(S7),
             (unsigned long long)cpu_harness_gpr(S1), (unsigned long long)epc,
             (unsigned long long)cpu_harness_gpr(S2), cause, (unsigned long long)cpu_harness_gpr(R0));
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

static void cop1_case(enum cpu_engine e, const char *name, uint32_t word)
{
   struct mips_program p;
   size_t at;
   p.count = 0;
   emit_li(&p, T0, 0x14000000u);   /* CU0 | FR, CU1 clear */
   emit(&p, mips_mtc0(T0, 12));
   at = emit(&p, word);
   emit_stop(&p);
   load_handler();
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   check(e, name, (uint64_t)(int64_t)(int32_t)(BASE + 4 * (uint32_t)at), 0x1000002Cu);
}

static void mfc0_user_case(enum cpu_engine e)
{
   struct mips_program p, u;
   p.count = u.count = 0;
   emit(&u, mips_mfc0(R0, 12));
   emit(&u, mips_nop());
   cpu_harness_load(USER_CODE, u.words, u.count);
   emit_li(&p, T0, ((USER_CODE >> 12) << 6) | (3u << 3) | 6u | 1u);
   emit(&p, mips_mtc0(T0, 2));
   emit_li(&p, T0, 1u);
   emit(&p, mips_mtc0(T0, 3));
   emit(&p, mips_mtc0(R0, 5));
   emit_li(&p, T0, 0x00010000u);
   emit(&p, mips_mtc0(T0, 10));
   emit(&p, mips_mtc0(R0, 0));
   emit(&p, mips_tlbwi());
   emit(&p, mips_mtc0(T0, 14));
   emit_li(&p, T0, 0x04000012u);   /* FR | KSU user | EXL; CU0 clear */
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_eret());
   emit(&p, mips_nop());
   load_handler();
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s MFC0 r0 in user mode: did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   check(e, "MFC0 r0 in user mode", 0x10000u, 0x2Cu);
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      cop1_case(e, "MFC1 r0, f2 with CU1 clear", 0x44000000u | (2u << 11));
      cop1_case(e, "DMFC1 r0, f2 with CU1 clear", 0x44200000u | (2u << 11));
      cop1_case(e, "CFC1 r0, $31 with CU1 clear", 0x44400000u | (31u << 11));
      mfc0_user_case(e);
   }
   return failures ? 1 : 0;
}
