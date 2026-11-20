/* With Wired above 31, MFC0 Random reads span 0..63 (n64-systemtest tlb/mod.rs
 * "Wired OOB/Random": over up to 10,000 reads with a varying gap it must see
 * a value below 10 and one above 54). The program reads Random 256 times
 * with a gap that grows by one NOP-loop iteration each time and keeps the
 * minimum and maximum. Wired below 32 keeps Random in [Wired, 31]. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u

static void program(struct mips_program *p, uint32_t wired)
{
   size_t loop, spin;
   p->count = 0;
   emit(p, mips_nop());
   emit_li(p, T0, wired);
   emit(p, mips_mtc0(T0, 6));                  /* Wired */
   emit_li(p, S0, 100);                        /* min */
   emit(p, mips_or(S1, R0, R0));               /* max */
   emit_li(p, S2, 256);                        /* reads */
   emit(p, mips_or(S3, R0, R0));               /* gap */
   loop = emit(p, mips_mfc0(T1, 1));           /* Random */
   emit(p, mips_r(T1, S0, T2, 0, 0x2B));       /* sltu t2, t1, s0 */
   emit(p, mips_beq(T2, R0, 2));
   emit(p, mips_nop());
   emit(p, mips_or(S0, T1, R0));
   emit(p, mips_r(S1, T1, T2, 0, 0x2B));       /* sltu t2, s1, t1 */
   emit(p, mips_beq(T2, R0, 2));
   emit(p, mips_nop());
   emit(p, mips_or(S1, T1, R0));
   emit(p, mips_addiu(S3, S3, 1));
   emit(p, mips_or(T3, S3, R0));
   spin = emit(p, mips_addiu(T3, T3, -1));
   emit(p, mips_bne(T3, R0, (int16_t)(spin - p->count - 1)));
   emit(p, mips_nop());
   emit(p, mips_addiu(S2, S2, -1));
   emit(p, mips_bne(S2, R0, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
   emit_stop(p);
}

int main(void)
{
   static const uint32_t wired_values[] = { 32, 60, 63, 96, 0, 10, 31 };
   struct mips_program p;
   enum cpu_engine e;
   size_t i;
   int failures = 0;

   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
      for (i = 0; i < sizeof(wired_values) / sizeof(wired_values[0]); ++i) {
         const uint32_t w = wired_values[i] & 63;
         uint64_t lo, hi;
         int ok;
         program(&p, wired_values[i]);
         if (!cpu_harness_run(e, p.words, p.count, CODE)) {
            printf("FAIL %s: did not stop\n", cpu_engine_names[e]);
            failures++;
            continue;
         }
         lo = cpu_harness_gpr(S0);
         hi = cpu_harness_gpr(S1);
         ok = w >= 32 ? (lo < 10 && hi > 54 && hi <= 63) : (lo >= w && hi <= 31);
         printf("%s %-18s Wired %u: Random seen in [%llu..%llu]\n", ok ? "ok  " : "FAIL",
                cpu_engine_names[e], wired_values[i], (unsigned long long)lo, (unsigned long long)hi);
         failures += !ok;
      }
   return failures ? 1 : 0;
}
