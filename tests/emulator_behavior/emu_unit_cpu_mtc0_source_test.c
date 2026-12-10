/* MTC0 reads its source register and never writes it. Writing Status from a
 * register with bit 19 set (a bit Status does not keep) must leave the
 * register's value intact; the instruction set has no COP0 move that changes
 * rt (ares cpu/interpreter-scc.cpp MTC0 takes rt as a const register). */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u

int main(void)
{
   enum cpu_engine e;
   int failures = 0;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      struct mips_program p;
      const uint64_t value = UINT64_C(0xFFFFFFFF340800F0); /* sign-extended, bit 19 set, IE clear */
      p.count = 0;
      emit(&p, mips_mtc0(T0, 12));
      emit(&p, mips_or(S0, T0, R0));
      emit(&p, mips_mfc0(S1, 12));
      emit_stop(&p);
      cpu_harness_set_gpr(T0, value);
      if (!cpu_harness_run(e, p.words, p.count, CODE)) {
         printf("FAIL %-18s did not stop\n", cpu_engine_names[e]);
         failures++;
         continue;
      }
      if (cpu_harness_gpr(S0) != value || ((cpu_harness_gpr(S1) >> 19) & 1) != 0) {
         printf("FAIL %-18s source 0x%llx after MTC0 (want 0x%llx), Status 0x%llx (bit 19 must read 0)\n",
                cpu_engine_names[e], (unsigned long long)cpu_harness_gpr(S0), (unsigned long long)value,
                (unsigned long long)cpu_harness_gpr(S1));
         failures++;
      } else
         printf("ok   %-18s MTC0 Status leaves its source register alone\n", cpu_engine_names[e]);
   }
   return failures ? 1 : 0;
}
