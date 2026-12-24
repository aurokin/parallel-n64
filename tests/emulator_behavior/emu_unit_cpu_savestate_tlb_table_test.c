/* A damaged savestate can hold a TLB entry that spans all of memory. Its pages
 * past physical 0x40000000 used to lead to mapped addresses, one of them to
 * itself, and the first access through that page was translated for ever: the
 * frontend hung. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "main/savestates.h"
#include "r4300/r4300_core.h"
#include "r4300/tlb.h"

#define CODE 0x00001000u
#define LOOP 0xc0002000u    /* physical 0x40002000 in the entry below */

static unsigned char state[24u << 20];
static int hook_failures;

static void damaged_load(void)
{
   tlb entry = {0};
   entry.g = 1;
   entry.v_even = entry.d_even = 1;
   entry.end_even = UINT32_MAX;
   tlb_e[0] = entry;
   if (!savestates_save_m64p(state, sizeof(state))
         || !savestates_load_m64p(state, savestates_get_m64p_size()))
      hook_failures++;
}

int main(void)
{
   enum cpu_engine e;
   int store, failures = 0;
   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_hook(damaged_load);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      for (store = 0; store < 2; ++store)
      {
         struct mips_program p = {0};
         emit_li(&p, T1, LOOP);
         emit_li(&p, T2, CPU_HARNESS_HOOK);
         emit(&p, mips_sw(R0, 0, T2));
         emit(&p, mips_nop());
         emit(&p, store ? mips_sw(R0, 0, T1) : mips_lw(T3, 0, T1));
         emit_stop(&p);
         if (!cpu_harness_run(e, p.words, p.count, CODE))
         {
            printf("FAIL %s: the program did not go on after the %s\n", cpu_engine_names[e], store ? "store" : "load");
            failures++;
         }
      }
   if (hook_failures)
      printf("FAIL %d saves or loads\n", hook_failures);
   else if (!failures)
      printf("ok   an access through a damaged TLB entry ends\n");
   return failures || hook_failures;
}
