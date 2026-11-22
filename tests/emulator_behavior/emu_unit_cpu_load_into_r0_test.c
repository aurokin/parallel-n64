/* A load whose destination is r0 still performs its access: a TLB miss on it
 * raises TLBL (n64-systemtest tlb/exceptions.rs "TLB: Read after 4k page,
 * expect TLBL" and "LW tlb miss test (32 bit)" load into $zero and expect the
 * exception; ares runs every load through its memory path and discards the
 * value only at register write-back), and the loaded value never reaches r0.
 * Each case loads into r0 from unmapped kuseg 0x00201230 (TLB miss), then
 * from RDRAM holding a nonzero word. The handler, at both the refill and the
 * general vector, records EPC (s1) and Cause (s2), counts entries (s7) and
 * resumes after the load. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define BASE (0x80000000u | CODE)
#define DATA 0x00001F00u

static int failures;

static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit(&h, mips_addiu(K1, S1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x000, h.words, h.count);
   cpu_harness_load(0x180, h.words, h.count);
}

static void run(enum cpu_engine e, const char *name, unsigned opcode)
{
   static const uint32_t data[2] = { 0x12345678u, 0x9ABCDEF0u };
   struct mips_program p;
   size_t at;
   uint64_t epc;
   p.count = 0;
   emit_li(&p, T1, 0x00201230u);
   emit_li(&p, T2, 0x80000000u | DATA);
   at = emit(&p, mips_i(opcode, T1, R0, 0));
   emit(&p, mips_i(opcode, T2, R0, 0));
   emit_stop(&p);
   load_handler();
   cpu_harness_load(DATA, data, 2);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   epc = (uint64_t)(int64_t)(int32_t)(BASE + 4 * (uint32_t)at);
   if (cpu_harness_gpr(S7) != 1 || cpu_harness_gpr(S1) != epc
         || (cpu_harness_gpr(S2) & 0x7C) != (2 << 2)) {
      printf("FAIL %-18s %s: %llu exceptions, EPC 0x%llx (want 0x%llx), Cause 0x%llx (want TLBL)\n",
             cpu_engine_names[e], name, (unsigned long long)cpu_harness_gpr(S7),
             (unsigned long long)cpu_harness_gpr(S1), (unsigned long long)epc,
             (unsigned long long)cpu_harness_gpr(S2));
      failures++;
   } else if (cpu_harness_gpr(R0) != 0) {
      printf("FAIL %-18s %s: r0 = 0x%llx after the load from RDRAM\n", cpu_engine_names[e], name,
             (unsigned long long)cpu_harness_gpr(R0));
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

int main(void)
{
   static const struct { const char *name; unsigned opcode; } loads[] = {
      { "LB", 0x20 }, { "LH", 0x21 }, { "LWL", 0x22 }, { "LW", 0x23 }, { "LBU", 0x24 },
      { "LHU", 0x25 }, { "LWR", 0x26 }, { "LWU", 0x27 }, { "LDL", 0x1A }, { "LDR", 0x1B },
      { "LL", 0x30 }, { "LD", 0x37 },
   };
   enum cpu_engine e;
   size_t i;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
      for (i = 0; i < sizeof(loads) / sizeof(loads[0]); ++i)
         run(e, loads[i].name, loads[i].opcode);
   return failures ? 1 : 0;
}
