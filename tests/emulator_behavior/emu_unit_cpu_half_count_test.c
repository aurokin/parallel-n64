/* An instruction charged half a Count tick (count_shift 1): over any stretch of
 * code Count moves by half the instructions, wherever the engine brings it up
 * to date, and a savestate keeps the half tick that Count does not show yet. */
#include <stdint.h>
#include <stdio.h>

#include "main/savestates.h"
#include "r4300/cached_interp.h"
#include "r4300/r4300.h"
#include "r4300/r4300_core.h"
#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define PASSES 100
#define COP0_COUNT 9

static int failures;
static unsigned char state[24u << 20];

/* Saves and loads at once, as a fresh process would go on from the state. */
static void save_and_load(void)
{
   int ok = savestates_save_m64p(state, sizeof(state));
   if (ok && get_r4300_emumode() != 0)
   {
      free_blocks();
      init_blocks();
      savestates_load_set_pc(UINT32_C(0xa4000040));
   }
   if (!ok || !savestates_load_m64p(state, savestates_get_m64p_size()))
   {
      puts("FAIL the state did not save and load");
      failures++;
   }
}

/* Count over PASSES passes of a loop of `length` instructions, a store to the
 * hook among them. */
static void test_loop(enum cpu_engine e, unsigned length, int with_state)
{
   const uint32_t expected = PASSES * length / 2;
   struct mips_program p;
   size_t loop;
   unsigned i, got;

   p.count = 0;
   emit_li(&p, K0, CPU_HARNESS_HOOK);
   emit(&p, mips_addiu(S0, R0, PASSES));
   emit(&p, mips_nop());
   emit(&p, mips_mfc0(S1, COP0_COUNT));
   loop = p.count;
   emit(&p, mips_sw(R0, 0, K0));
   for (i = 4; i < length; ++i)
      emit(&p, mips_nop());
   emit(&p, mips_addiu(S0, S0, -1));
   emit(&p, mips_bne(S0, R0, (int16_t)(loop - p.count - 1)));
   emit(&p, mips_nop());
   emit(&p, mips_mfc0(S2, COP0_COUNT));
   emit_stop(&p);

   cpu_harness_set_hook(with_state ? save_and_load : NULL);
   if (!cpu_harness_run(e, p.words, p.count, CODE))
   {
      printf("FAIL %s did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   /* The two reads are PASSES * length + 1 instructions apart, so the odd one
    * may show as a tick. */
   got = (uint32_t)(cpu_harness_gpr(S2) - cpu_harness_gpr(S1));
   printf("%s %-18s %u passes of %u instructions%s: Count +%u, expected %u or one more\n",
         got - expected <= 1 ? "ok  " : "FAIL", cpu_engine_names[e], PASSES, length,
         with_state ? ", a state in each" : "", got, expected);
   failures += got - expected > 1;
}

int main(void)
{
   enum cpu_engine e;
   unsigned length;

   count_per_op = 1;
   count_shift = 1;
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      for (length = 4; length <= 9; ++length)
      {
         test_loop(e, length, 0);
         test_loop(e, length, 1);
      }
   return failures ? 1 : 0;
}
