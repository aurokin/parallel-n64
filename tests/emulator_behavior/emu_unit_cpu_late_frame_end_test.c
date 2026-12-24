/* The frontend gets control back only when a frame ends, so no program may
 * hold up the VI's event for long. Four did, each until a Compare up to 91 s
 * away or for ever: one that runs for more than a field without a branch (into
 * memory that was never filled), one that writes Compare before its first
 * branch, an interrupt that its handler, without a branch, never clears, and
 * one whose every VI comes due in a delay slot, where a store to MI_INTR_MASK
 * (and once a likely branch not taken) looked at the event queue. The store
 * leaves the event to its branch now. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define COP0_COUNT 9
#define COP0_COMPARE 11
#define COP0_STATUS 12
#define COP0_CAUSE 13
#define LOOP_END (CODE + 0xC0000)
/* A field is 500,000 Count while the VI is off, so three frame ends take two
 * fields; fewer means that Count went round before the last. */
#define TWO_FIELDS 1000000u
#define SOON 0x01000000u

static unsigned frames, in_slot;
static uint32_t count;

static void frame_end(void)
{
   if (cpu_harness_gpr(S0)) /* the handler ran; before, Cause has its power-on value */
      in_slot |= cpu_harness_cp0(COP0_CAUSE) >> 31;
   if (++frames < 3)
      return;
   count = cpu_harness_cp0(COP0_COUNT);
   cpu_harness_stop();
}

int main(void)
{
   static const char *const names[] = {
      "no branch for a field", "Compare before the first branch", "interrupt that stays pending",
      "likely branch in a delay slot", "MI_INTR_MASK in a delay slot"
   };
   enum cpu_engine e;
   unsigned i;
   int failures = 0;

   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_frame_hook(frame_end);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
      for (i = 0; i < 5; ++i)
      {
         struct mips_program p = {0};
         int ok;

         frames = count = in_slot = 0;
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
         else if (i > 2)
         {
            /* Clears the VI interrupt and counts its calls in S0. */
            const uint32_t handler[] = {
               mips_lui(K0, 0xA440), mips_sw(R0, 0x10, K0), mips_addiu(S0, S0, 1), mips_eret()
            };
            uint32_t back[2] = { 0, mips_i(0x15, R0, R0, 1) /* BNEL */ };

            if (i == 4)
            {
               back[1] = mips_sw(T2, 0x0C, T0);
               cpu_harness_load(0x180, handler, 4);
               emit(&p, mips_lui(T0, 0xA430));
               emit(&p, mips_ori(T2, R0, 0x0080));
               emit(&p, mips_sw(T2, 0x0C, T0)); /* MI_INTR_MASK: VI on */
               emit(&p, mips_ori(T1, R0, 0x0401));
               emit(&p, mips_mtc0(T1, COP0_STATUS));
            }
            /* Less than a field of NOPs, then back to their start. After more
             * than one, the next VI would be due at the jump itself. */
            back[0] = mips_j(0x80000000u | (CODE + 4 * (uint32_t)p.count));
            cpu_harness_load(LOOP_END, back, 2);
            emit(&p, mips_nop());
            cpu_harness_run(e, p.words, p.count, CODE);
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
         ok = frames == 3 && count >= TWO_FIELDS && count < SOON;
         if (i == 4) /* the handler ran, and never from the slot (Cause.BD): that lost the branch */
            ok = ok && cpu_harness_gpr(S0) >= 2 && !in_slot;
         printf("%u frames by Count %08x%s\n", frames, count, ok ? "" : "  FAIL");
         failures += !ok;
      }
   return failures != 0;
}
