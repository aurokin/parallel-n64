/* A program that runs off the end of RDRAM, or jumps where no memory answers,
 * must not take the frontend with it. The fetches read 0, as loads there do,
 * so the CPU runs NOPs: it still takes interrupts, frames still end, and the
 * TLB refill at the end of kseg1 still comes. The core used to read the
 * instruction through a null pointer, or past the end of the cartridge
 * image. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define STATUS_BASE 0x24000000u     /* CU0 | FR: the harness's power-on value */
#define TIMER_AFTER 0x4000u         /* Count: 8192 instructions */

static int failures;
static unsigned frames;

static void check(enum cpu_engine e, const char *what, const char *where, int ok)
{
   if (!ok)
   {
      printf("FAIL %s: %s, %s\n", cpu_engine_names[e], where, what);
      failures++;
   }
}

/* Both vectors count the exception, keep EPC and Cause, and stop. */
static void load_handlers(void)
{
   struct mips_program h = {0};
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(S1, 14));
   emit(&h, mips_mfc0(S2, 13));
   emit_stop(&h);
   cpu_harness_load(0x000, h.words, h.count);
   cpu_harness_load(0x180, h.words, h.count);
}

static uint32_t jump_with_timer(enum cpu_engine e, uint32_t target, const char *where)
{
   struct mips_program p = {0};
   emit_li(&p, T0, STATUS_BASE | 0x8001);   /* IM7, IE */
   emit_li(&p, T1, target);
   emit(&p, mips_mfc0(T2, 9));
   emit(&p, mips_addiu(T2, T2, TIMER_AFTER));
   emit(&p, mips_mtc0(T2, 11));
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_jr(T1));
   emit(&p, mips_nop());
   load_handlers();
   check(e, "did not stop", where, cpu_harness_run(e, p.words, p.count, CODE) == 1);
   check(e, "one exception, the timer's", where,
         cpu_harness_gpr(S7) == 1 && (cpu_harness_gpr(S2) & 0x807c) == 0x8000);
   return (uint32_t)cpu_harness_gpr(S1);
}

static void frame_end(void)
{
   if (++frames == 3)
      cpu_harness_stop();
}

/* A frozen game: nothing enabled, no way back to code. */
static void frames_still_end(enum cpu_engine e)
{
   struct mips_program p = {0};
   emit_li(&p, T0, STATUS_BASE);
   emit(&p, mips_mtc0(T0, 12));
   emit_li(&p, T1, 0x80800000);
   emit(&p, mips_jr(T1));
   emit(&p, mips_nop());
   frames = 0;
   cpu_harness_set_frame_hook(frame_end);
   cpu_harness_run(e, p.words, p.count, CODE);
   cpu_harness_set_frame_hook(NULL);
   check(e, "frames stopped ending", "frozen past the end of RDRAM", frames == 3);
}

int main(void)
{
   static const struct { uint32_t target; const char *where; } cases[] = {
      { 0x80800000, "past the end of RDRAM" },
      { 0x807fffe0, "off the end of RDRAM" },
      { 0xb0123454, "past the end of the cartridge image" },
      { 0x90001ff0, "off the end of the cartridge image" },
      { 0xa4600000, "device registers" },
   };
   enum cpu_engine e;
   size_t i;
   uint32_t epc[2][sizeof(cases) / sizeof(cases[0])];
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
      {
         epc[e][i] = jump_with_timer(e, cases[i].target, cases[i].where);
         check(e, "the timer came at the wrong place", cases[i].where,
               epc[e][i] - cases[i].target > 4 * (TIMER_AFTER / 2 - 32)
               && epc[e][i] - cases[i].target <= 4 * (TIMER_AFTER / 2));
      }
      frames_still_end(e);
   }
   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
      check(ENGINE_CACHED, "EPC differs from the pure interpreter's", cases[i].where, epc[0][i] == epc[1][i]);
   if (!failures)
      printf("ok   code in empty memory runs as NOPs on all engines\n");
   return failures != 0;
}
