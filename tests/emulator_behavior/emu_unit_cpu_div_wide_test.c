/* DIV by a register that holds no sign-extended word. The VR4300 divides the
 * low word of rs by all 64 bits of rt, so the quotient is not the one of the
 * low words. The rule these results come from gives what a console wrote for
 * all 16384 random pairs of Thar0's N64-CPU-Tests; the first six pairs are
 * ordinary ones, which the rule leaves as they were. Each engine runs one
 * loop over the table, so the block JIT meets both kinds in one block, with
 * the DIV in the middle of a block and in the slot of a taken branch. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE    0x00001000u
#define TABLE   0x00100000u
#define RESULTS 0x00180000u

static int run(int in_slot)
{
   const uint32_t div = 0x0000001Au | (T0 << 21) | (T1 << 16);   /* DIV t0, t1 */
   /* rs, rt, LO, HI */
   static const uint64_t table[][4] = {
      { 0x0000000000000064ull, 0x0000000000000007ull, 0x000000000000000Eull, 0x0000000000000002ull },
      { 0xFFFFFFFFFFFFFF9Cull, 0x0000000000000007ull, 0xFFFFFFFFFFFFFFF2ull, 0xFFFFFFFFFFFFFFFEull },
      { 0x0000000000000064ull, 0xFFFFFFFFFFFFFFF9ull, 0xFFFFFFFFFFFFFFF2ull, 0x0000000000000002ull },
      { 0x0000000000000005ull, 0x0000000000000000ull, 0xFFFFFFFFFFFFFFFFull, 0x0000000000000005ull },
      { 0xFFFFFFFFFFFFFFFBull, 0x0000000000000000ull, 0x0000000000000001ull, 0xFFFFFFFFFFFFFFFBull },
      { 0xFFFFFFFF80000000ull, 0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFF80000000ull, 0x0000000000000000ull },
      { 0x0000000000000064ull, 0x0000000100000007ull, 0x0000000000000000ull, 0x0000000000000064ull },
      { 0x0000000000000064ull, 0xFFFFFFFF00000007ull, 0x0000000055555555ull, 0xFFFFFFFFAAAAAB11ull },
      { 0xFFFFFFFFFFFFFF9Cull, 0x7FFFFFFF00000007ull, 0x0000000000000000ull, 0xFFFFFFFFFFFFFF9Cull },
      { 0x0000000000000064ull, 0x00000000FFFFFFF9ull, 0xFFFFFFFFAAAAAAABull, 0xFFFFFFFFAAAAAB11ull },
      { 0xDEADBEEF00000064ull, 0x80000000FFFFFFF9ull, 0x0000000000000000ull, 0x0000000000000064ull },
      { 0x0000000012345678ull, 0x1234567800000003ull, 0x0000000000000000ull, 0x0000000012345678ull },
      { 0x000000007FFFFFFFull, 0x0000000180000001ull, 0xFFFFFFFFAAAAAAABull, 0x0000000055555554ull },
      { 0x0000000000000000ull, 0x0000000500000000ull, 0x0000000000000000ull, 0x0000000000000000ull },
   };
   enum { N = sizeof(table) / sizeof(table[0]) };
   uint32_t words[N * 4];
   struct mips_program p = {0};
   enum cpu_engine e;
   size_t i, loop;
   int failures = 0;

   for (i = 0; i < N; ++i)
   {
      words[4 * i + 0] = (uint32_t)(table[i][0] >> 32);
      words[4 * i + 1] = (uint32_t)table[i][0];
      words[4 * i + 2] = (uint32_t)(table[i][1] >> 32);
      words[4 * i + 3] = (uint32_t)table[i][1];
   }
   emit_li(&p, S0, UINT32_C(0x80000000) | TABLE);
   emit_li(&p, S1, UINT32_C(0x80000000) | RESULTS);
   emit(&p, mips_addiu(S2, R0, N));
   loop = p.count;
   emit(&p, mips_ld(T0, 0, S0));
   emit(&p, mips_ld(T1, 8, S0));
   if (in_slot)
   {
      emit(&p, mips_beq(R0, R0, 2));
      emit(&p, div);
      emit(&p, mips_addiu(S0, S0, 16));   /* jumped over */
   }
   else
      emit(&p, div);
   emit(&p, 0x00000012u | (T2 << 11));                /* MFLO t2 */
   emit(&p, 0x00000010u | (T3 << 11));                /* MFHI t3 */
   emit(&p, mips_sd(T2, 0, S1));
   emit(&p, mips_sd(T3, 8, S1));
   emit(&p, mips_addiu(S0, S0, 16));
   emit(&p, mips_addiu(S2, S2, -1));
   emit(&p, mips_bne(S2, R0, (int16_t)((int)loop - (int)p.count - 1)));
   emit(&p, mips_addiu(S1, S1, 16));
   emit_stop(&p);

   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      cpu_harness_load(TABLE, words, N * 4);
      if (cpu_harness_run(e, p.words, p.count, CODE) != 1)
      {
         printf("FAIL %s did not finish\n", cpu_engine_names[e]);
         failures++;
         continue;
      }
      for (i = 0; i < N; ++i)
      {
         const uint32_t at = RESULTS + 16 * (uint32_t)i;
         const uint64_t lo = (uint64_t)cpu_harness_read_word(at) << 32 | cpu_harness_read_word(at + 4);
         const uint64_t hi = (uint64_t)cpu_harness_read_word(at + 8) << 32 | cpu_harness_read_word(at + 12);
         if (lo != table[i][2] || hi != table[i][3])
         {
            printf("FAIL %s%s %016llx / %016llx: LO %016llx HI %016llx, want %016llx %016llx\n", cpu_engine_names[e],
                   in_slot ? " (slot)" : "", (unsigned long long)table[i][0], (unsigned long long)table[i][1],
                   (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)table[i][2],
                   (unsigned long long)table[i][3]);
            failures++;
         }
      }
   }
   return failures;
}

int main(void)
{
   const int failures = run(0) + run(1);
   if (!failures)
      printf("ok DIV by a wide register\n");
   return failures != 0;
}
