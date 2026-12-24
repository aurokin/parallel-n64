/* The RCP's memories take a CPU store as one 32-bit bus word whatever its
 * size: SB and SH write the source register shifted so that the stored bytes
 * are in their lanes, with its other bytes around them, and SD writes only its
 * first word (n64-systemtest spmem "SB", "SH", "SD"). RDRAM takes just the
 * bytes stored. */
#include <stdio.h>

#include "support/cpu_harness.h"

static int failures;

static void check(enum cpu_engine engine, const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %s %s: %016llx, want %016llx\n", cpu_engine_names[engine], what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   }
}

/* Fills the doubleword at `target`, applies `store` to it (from T1, based on
 * T0) and leaves its words in S0 and S1. */
static void run(enum cpu_engine engine, uint32_t target, uint32_t store)
{
   struct mips_program p = {0};

   cpu_harness_set_gpr(T1, UINT64_C(0x0123456789ABCDEF));
   emit_li(&p, T0, target);
   emit_li(&p, T2, 0x55555555);
   emit(&p, mips_sw(T2, 0, T0));
   emit(&p, mips_sw(T2, 4, T0));
   emit(&p, store);
   emit(&p, mips_lw(S0, 0, T0));
   emit(&p, mips_lw(S1, 4, T0));
   emit_stop(&p);
   check(engine, "program stopped", cpu_harness_run(engine, p.words, p.count, 0x1000), 1);
}

int main(void)
{
   static const struct { const char *name; uint32_t store, device[2], rdram[2]; } cases[] = {
      { "SB 0", 0, { 0xEF000000, 0x55555555 }, { 0xEF555555, 0x55555555 } },
      { "SB 1", 1, { 0xCDEF0000, 0x55555555 }, { 0x55EF5555, 0x55555555 } },
      { "SB 3", 3, { 0x89ABCDEF, 0x55555555 }, { 0x555555EF, 0x55555555 } },
      { "SH 0", 0x100, { 0xCDEF0000, 0x55555555 }, { 0xCDEF5555, 0x55555555 } },
      { "SH 2", 0x102, { 0x89ABCDEF, 0x55555555 }, { 0x5555CDEF, 0x55555555 } },
      { "SD", 0x200, { 0x01234567, 0x55555555 }, { 0x01234567, 0x89ABCDEF } },
   };
   enum cpu_engine e;
   unsigned i;

   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
      {
         const int16_t offset = (int16_t)(cases[i].store & 0xFF);
         const uint32_t store = cases[i].store >> 8 == 0 ? mips_sb(T1, offset, T0)
            : cases[i].store >> 8 == 1 ? mips_sh(T1, offset, T0) : mips_sd(T1, offset, T0);
         run(e, UINT32_C(0xA4000800), store);
         check(e, cases[i].name, (uint32_t)cpu_harness_gpr(S0), cases[i].device[0]);
         check(e, cases[i].name, (uint32_t)cpu_harness_gpr(S1), cases[i].device[1]);
         run(e, UINT32_C(0xA0100000), store);
         check(e, cases[i].name, (uint32_t)cpu_harness_gpr(S0), cases[i].rdram[0]);
         check(e, cases[i].name, (uint32_t)cpu_harness_gpr(S1), cases[i].rdram[1]);
      }
   if (!failures)
      printf("ok store widths at the RCP's memories and RDRAM\n");
   return failures != 0;
}
