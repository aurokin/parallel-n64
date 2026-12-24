/* The frontend gets control back only when a frame ends, so no program may
 * hold up the VI's event for long. Three did, each until a Compare up to 91 s
 * away or for ever: one that runs for more than a field without a branch (into
 * memory that was never filled), one that writes Compare before its first
 * branch, and an interrupt that its handler, without a branch, never clears. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define COP0_COUNT 9
#define COP0_COMPARE 11
#define COP0_STATUS 12
#define COP0_CAUSE 13
/* A field is 500,000 Count while the VI is off. */
#define SOON 0x01000000u

static unsigned frames;
static uint32_t count;

static void frame_end(void)
{
   if (++frames < 3)
      return;
   count = cpu_harness_cp0(COP0_COUNT);
   cpu_harness_stop();
}

int main(void)
{
   static const char *const names[] = {
      "no branch for a field", "Compare before the first branch", "interrupt that stays pending"
   };
   enum cpu_engine e;
   unsigned i;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_frame_hook(frame_end);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      for (i = 0; i < 3; ++i)
      {
         struct mips_program p = {0};
         int ok;

         frames = count = 0;
         printf("%s, %s: ", cpu_engine_names[e], names[i]);
         if (i < 2)
         {
            emit(&p, mips_lui(T0, 0x4000));
            emit(&p, mips_mtc0(T0, COP0_COMPARE));
         }
         if (i == 0)
            /* RDRAM is clear: NOPs to its end and on. */
            cpu_harness_run(e, p.words, p.count, CODE);
         else if (i == 1)
         {
            emit(&p, mips_beq(R0, R0, -1));
            emit(&p, mips_nop());
            cpu_harness_run_boot(e, p.words, p.count);
         }
         else
         {
            const uint32_t handler[] = { mips_nop(), mips_eret() };

            cpu_harness_load(0x180, handler, 2);
            emit(&p, mips_ori(T0, R0, 0x0100));
            emit(&p, mips_ori(T1, R0, 0x0101));
            emit(&p, mips_mtc0(T0, COP0_CAUSE));
            emit(&p, mips_mtc0(T1, COP0_STATUS));
            emit(&p, mips_beq(R0, R0, -1));
            emit(&p, mips_nop());
            cpu_harness_run(e, p.words, p.count, CODE);
         }
         ok = frames == 3 && count < SOON;
         printf("%u frames by Count %08x%s\n", frames, count, ok ? "" : "  FAIL");
         failures += !ok;
      }
   return failures != 0;
}
