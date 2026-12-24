/* LL and SC: a conditional store does not clear the link bit, so a second one
 * after the same linked load stores as well, at any address; ERET clears it
 * (Accu64 1643 and 1644, on a console). */
#include <stdio.h>

#include "support/cpu_harness.h"

#include "r4300/cp0.h"

#define CODE UINT32_C(0x1000)
#define DATA UINT32_C(0x00100000)

static int failures;

static void check(enum cpu_engine engine, const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %s %s: %016llx, want %016llx\n", cpu_engine_names[engine], what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   }
}

/* `store` is SC (0x38) or SCD (0x3c), `load` its linked load. */
static void run(enum cpu_engine engine, unsigned load, unsigned store)
{
   const uint32_t zeros[6] = { 0 };
   const unsigned low = store == 0x3c;   /* the word of a doubleword that holds a small number */
   struct mips_program p = {0};
   uint32_t after;

   cpu_harness_load(DATA, zeros, 6);
   emit_li(&p, T0, UINT32_C(0x80000000) | DATA);
   after = UINT32_C(0x80000000) | (CODE + 4 * ((uint32_t)p.count + 12));
   emit(&p, mips_lui(T1, (uint16_t)(after >> 16)));
   emit(&p, mips_ori(T1, T1, (uint16_t)after));
   emit(&p, mips_mtc0(T1, CP0_EPC_REG));
   emit(&p, mips_ori(S0, R0, 0x11));
   emit(&p, mips_ori(S1, R0, 0x22));
   emit(&p, mips_ori(S2, R0, 0x33));
   emit(&p, mips_nop());
   emit(&p, mips_i(load, T0, T2, 0));
   emit(&p, mips_i(store, T0, S0, 0));
   emit(&p, mips_i(store, T0, S1, 8));
   emit(&p, mips_eret());
   emit(&p, mips_nop());
   emit(&p, mips_i(store, T0, S2, 16));   /* `after` */
   emit_stop(&p);
   check(engine, "program stopped", cpu_harness_run(engine, p.words, p.count, CODE), 1);
   check(engine, "first store", cpu_harness_gpr(S0), 1);
   check(engine, "second store", cpu_harness_gpr(S1), 1);
   check(engine, "store after ERET", cpu_harness_gpr(S2), 0);
   check(engine, "first word", cpu_harness_read_word(DATA + 4 * low), 0x11);
   check(engine, "second word", cpu_harness_read_word(DATA + 8 + 4 * low), 0x22);
   check(engine, "word after ERET", cpu_harness_read_word(DATA + 16 + 4 * low), 0);
}

int main(void)
{
   enum cpu_engine e;

   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      run(e, 0x30, 0x38);
      run(e, 0x34, 0x3c);
   }
   if (!failures)
      printf("ok conditional stores and the link bit\n");
   return failures != 0;
}
