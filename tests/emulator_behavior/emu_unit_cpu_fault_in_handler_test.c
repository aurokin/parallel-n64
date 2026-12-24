/* A game whose exception handler faults itself has crashed for good: every
 * fault leads back to the general vector. The machine still runs, so frames
 * must still end; otherwise retro_run never returns and the frontend hangs
 * with the game. A handler without a branch never reached an event check,
 * and one that faults at its first instruction did not even move Count. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define SW_UNMAPPED 0xAC000000u        /* sw zero, 0(zero): TLB refill */
#define LW_MISALIGNED 0x8C0D0001u      /* lw t5, 1(zero): address error */
#define RESERVED 0x4C000000u           /* COP3 */
#define BEQ_NEXT 0x10000001u           /* beq zero, zero, past the slot */

static unsigned frames;

static void frame_end(void)
{
   if (++frames == 3)
      cpu_harness_stop();
}

int main(void)
{
   static const struct { const char *name; uint32_t words[3]; } handlers[] = {
      { "store to unmapped memory first", { SW_UNMAPPED } },
      { "misaligned load first", { LW_MISALIGNED } },
      { "reserved instruction first", { RESERVED } },
      { "reserved instruction after a NOP", { 0, RESERVED } },
      { "store to unmapped memory after a NOP", { 0, SW_UNMAPPED } },
      { "store to unmapped memory in a delay slot", { BEQ_NEXT, SW_UNMAPPED } },
      { "reserved instruction in a delay slot", { BEQ_NEXT, RESERVED } },
   };
   enum cpu_engine e;
   size_t i;
   int failures = 0;
   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_frame_hook(frame_end);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      for (i = 0; i < sizeof(handlers) / sizeof(handlers[0]); ++i)
      {
         struct mips_program p = {0};
         emit(&p, 0x0000000Du);   /* BREAK */
         emit(&p, mips_nop());
         cpu_harness_load(0x180, handlers[i].words, 3);
         frames = 0;
         printf("%s, %s: ", cpu_engine_names[e], handlers[i].name);
         cpu_harness_run(e, p.words, p.count, CODE);
         printf("%u frames\n", frames);
         failures += frames != 3;
      }
   return failures != 0;
}
