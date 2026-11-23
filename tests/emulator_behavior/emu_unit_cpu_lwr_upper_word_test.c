/* A partial LWR (address & 3 != 3, big-endian) merges memory into the low
 * word of rt and keeps its bits 63:32; only the full-word case sign-extends
 * like LW (n64-systemtest rdram/mod.rs "rdram: LWR", cached and uncached;
 * ares). The sequence 0x01234567 89abcdef is read at offsets 0..7 into
 * registers preset to 0xFEDCBA9876543210. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define DATA 0x00002000u

int main(void)
{
   static const uint64_t expected[8] = {
      0xFEDCBA9876543201ull, 0xFEDCBA9876540123ull, 0xFEDCBA9876012345ull, 0x0000000001234567ull,
      0xFEDCBA9876543289ull, 0xFEDCBA98765489ABull, 0xFEDCBA987689ABCDull, 0xFFFFFFFF89ABCDEFull,
   };
   static const uint32_t data[2] = { 0x01234567u, 0x89ABCDEFu };
   struct mips_program p;
   enum cpu_engine e;
   unsigned i, segment;
   int failures = 0;

   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      for (segment = 0; segment < 2; ++segment) {
         p.count = 0;
         emit(&p, mips_nop());
         emit_li(&p, S0, (segment ? 0xA0000000u : 0x80000000u) | DATA);
         for (i = 0; i < 8; ++i)
            emit(&p, mips_lwr(T0 + i, (int16_t)i, S0));
         emit_stop(&p);
         for (i = 0; i < 8; ++i)
            cpu_harness_set_gpr(T0 + i, 0xFEDCBA9876543210ull);
         cpu_harness_load(DATA, data, 2);
         if (!cpu_harness_run(e, p.words, p.count, CODE)) {
            printf("FAIL %s: did not stop\n", cpu_engine_names[e]);
            failures++;
            continue;
         }
         for (i = 0; i < 8; ++i)
            if (cpu_harness_gpr(T0 + i) != expected[i]) {
               printf("FAIL %-18s %s LWR offset %u: 0x%016llx want 0x%016llx\n", cpu_engine_names[e],
                      segment ? "uncached" : "cached", i,
                      (unsigned long long)cpu_harness_gpr(T0 + i), (unsigned long long)expected[i]);
               failures++;
            }
      }
   }
   printf("%d failures\n", failures);
   return failures ? 1 : 0;
}
