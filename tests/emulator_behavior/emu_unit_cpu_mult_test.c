/* MULT on operands that are not sign-extended 32-bit values: the VR4300
 * multiplies the whole 64-bit rs by rt sign-extended from bit 34 and returns
 * the sign-extended low and high words of the 64-bit product
 * (n64-systemtest arithmetic/mul.rs "MULT" table and "MULT (randomized)",
 * whose reference is exactly this; ares cpu/interpreter-ipu.cpp MULT).
 * Each engine runs one loop over a table of operand pairs loaded with LD. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define TABLE 0x00100000u
#define RESULTS 0x00180000u

struct pair { uint64_t rs, rt, hi, lo; };

static uint64_t se32(uint64_t v) { return (uint64_t)(int64_t)(int32_t)(uint32_t)v; }

static void reference(struct pair *p)
{
   const uint64_t rt35 = (uint64_t)((int64_t)(p->rt << 29) >> 29);
   const uint64_t product = p->rs * rt35;
   p->lo = se32(product);
   p->hi = se32(product >> 32);
}

int main(void)
{
   /* From the systemtest table (rs, rt, expected hi:lo). */
   static const uint64_t table[][4] = {
      { 0x00000000FFFFFFFFull, 0x10, 0x000000000000000Full, 0xFFFFFFFFFFFFFFF0ull },
      { 0x000000EEFFFFFFFFull, 0x10, 0x0000000000000EEFull, 0xFFFFFFFFFFFFFFF0ull },
      { 0x10, 0x000000EEFFFFFFFFull, 0xFFFFFFFFFFFFFFEFull, 0xFFFFFFFFFFFFFFF0ull },
      { 0x0000000012345678ull, 0x12334, 0x00000000000014B5ull, 0x0000000030EBF860ull },
      { 0x00000FF012345678ull, 0x12334, 0x0000000012212175ull, 0x0000000030EBF860ull },
   };
   enum { N = 1024 };
   static struct pair pairs[N];
   static uint32_t words[N * 4];
   uint64_t x = 0x9E3779B97F4A7C15ull;
   struct mips_program p;
   enum cpu_engine e;
   size_t i, loop;
   int failures = 0;

   for (i = 0; i < N; ++i) {
      if (i < sizeof(table) / sizeof(table[0])) {
         pairs[i].rs = table[i][0];
         pairs[i].rt = table[i][1];
      } else {
         x ^= x << 13; x ^= x >> 7; x ^= x << 17; pairs[i].rs = x;
         x ^= x << 13; x ^= x >> 7; x ^= x << 17; pairs[i].rt = x;
      }
      reference(&pairs[i]);
      if (i < sizeof(table) / sizeof(table[0]) && (pairs[i].hi != table[i][2] || pairs[i].lo != table[i][3])) {
         printf("FAIL reference disagrees with the systemtest table at %zu\n", i);
         failures++;
      }
      words[4 * i + 0] = (uint32_t)(pairs[i].rs >> 32);
      words[4 * i + 1] = (uint32_t)pairs[i].rs;
      words[4 * i + 2] = (uint32_t)(pairs[i].rt >> 32);
      words[4 * i + 3] = (uint32_t)pairs[i].rt;
   }

   p.count = 0;
   emit(&p, mips_nop());
   emit_li(&p, S0, 0x80000000u | TABLE);
   emit_li(&p, S1, 0x80000000u | RESULTS);
   emit_li(&p, S2, N);
   loop = emit(&p, mips_ld(A0, 0, S0));
   emit(&p, mips_ld(A1, 8, S0));
   emit(&p, mips_mult(A0, A1));
   emit(&p, mips_nop());
   emit(&p, mips_nop());
   emit(&p, mips_mflo(V0));
   emit(&p, mips_mfhi(V1));
   emit(&p, mips_sd(V0, 0, S1));
   emit(&p, mips_sd(V1, 8, S1));
   emit(&p, mips_addiu(S0, S0, 16));
   emit(&p, mips_addiu(S1, S1, 16));
   emit(&p, mips_addiu(S2, S2, -1));
   emit(&p, mips_bne(S2, R0, (int16_t)(loop - p.count - 1)));
   emit(&p, mips_nop());
   emit_stop(&p);

   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      int bad = 0;
      cpu_harness_load(TABLE, words, N * 4);
      if (!cpu_harness_run(e, p.words, p.count, CODE)) {
         printf("FAIL %s: did not stop\n", cpu_engine_names[e]);
         failures++;
         continue;
      }
      for (i = 0; i < N; ++i) {
         const uint32_t r = RESULTS + 16 * (uint32_t)i;
         const uint64_t lo = ((uint64_t)cpu_harness_read_word(r) << 32) | cpu_harness_read_word(r + 4);
         const uint64_t hi = ((uint64_t)cpu_harness_read_word(r + 8) << 32) | cpu_harness_read_word(r + 12);
         if (lo != pairs[i].lo || hi != pairs[i].hi) {
            if (bad++ < 3)
               printf("FAIL %s: MULT %016llx, %016llx -> hi %016llx lo %016llx, want %016llx %016llx\n",
                      cpu_engine_names[e], (unsigned long long)pairs[i].rs, (unsigned long long)pairs[i].rt,
                      (unsigned long long)hi, (unsigned long long)lo,
                      (unsigned long long)pairs[i].hi, (unsigned long long)pairs[i].lo);
         }
      }
      printf("%s %s: %d of %d pairs differ\n", bad ? "FAIL" : "ok  ", cpu_engine_names[e], bad, N);
      failures += bad != 0;
   }
   return failures ? 1 : 0;
}
