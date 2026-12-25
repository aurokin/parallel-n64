/* An ERET that goes round with no other instruction in between: it returns to
 * itself, or it is all there is at an exception vector and returns to the
 * instruction that raises the exception again. A console hangs in such a loop
 * while its picture stays on; here frames must go on ending, otherwise
 * retro_run never returns and the frontend hangs with the game. ERET counts
 * the instructions before it and not itself, so Count used to stand still.
 * An ordinary ERET keeps its timing: the first case compares Count. */
#include <stdio.h>

#include "r4300/r4300.h"
#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define KSEG0_CODE (0x80000000u | CODE)
#define BREAK 0x0000000Du
#define SW_UNMAPPED 0xAC000000u        /* sw zero, 0(zero): TLB refill */
#define COUNT 9
#define STATUS 12
#define EPC 14
#define EXL 0x24000002u

static unsigned frames;

static void frame_end(void)
{
   if (++frames == 3)
      cpu_harness_stop();
}

static struct mips_program returns_to(uint32_t epc)
{
   struct mips_program p = {0};
   emit_li(&p, T1, EXL);
   emit(&p, mips_mtc0(T1, STATUS));
   emit(&p, mips_lui(T0, epc >> 16));
   emit(&p, mips_ori(T0, T0, epc & 0xFFFF));
   emit(&p, mips_mtc0(T0, EPC));
   emit(&p, mips_nop());
   return p;
}

static int frames_end(enum cpu_engine e, const char *name, const struct mips_program *p, uint32_t vector)
{
   const uint32_t eret = mips_eret();
   if (vector)
      cpu_harness_load(vector & 0x1FFFFFFF, &eret, 1);
   frames = 0;
   printf("%s, %s: ", cpu_engine_names[e], name);
   cpu_harness_run(e, p->words, p->count, CODE);
   printf("%u frames\n", frames);
   return frames != 3;
}

/* Count between two reads with an ERET between them. */
static uint32_t eret_cost(enum cpu_engine e, int direct_jump)
{
   struct mips_program p;
   uint32_t after = 0;
   int pass;
   /* The first pass finds where the ERET returns to. */
   for (pass = 0; pass < 2; pass++)
   {
      p = returns_to(after);
      emit(&p, mips_mfc0(T2, COUNT));
      if (direct_jump)
      {
         emit(&p, 0x10000001u);        /* beq zero, zero, the ERET */
         emit(&p, mips_nop());
      }
      emit(&p, mips_eret());
      after = KSEG0_CODE + (uint32_t)p.count * 4;
      emit(&p, mips_mfc0(T3, COUNT));
      emit_li(&p, T4, CPU_HARNESS_STOP);
      emit(&p, mips_sw(R0, 0, T4));
      emit(&p, mips_nop());
   }
   cpu_harness_run(e, p.words, p.count, CODE);
   return (uint32_t)cpu_harness_gpr(T3) - (uint32_t)cpu_harness_gpr(T2);
}

int main(void)
{
   static const enum cpu_engine engines[] = { ENGINE_PURE, ENGINE_CACHED, ENGINE_BLOCK_JIT };
   size_t i;
   int failures = 0;
   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_claim_block_jit_variant();
   for (i = 0; i < sizeof(engines) / sizeof(engines[0]); ++i)
   {
      const enum cpu_engine e = engines[i];
      struct mips_program p = returns_to(0);

      cpu_harness_set_frame_hook(NULL);
      {
         const uint32_t plain = eret_cost(e, 0), jumped = eret_cost(e, 1);
         printf("%s, ordinary ERET: Count +%u, right after a branch +%u\n",
                cpu_engine_names[e], (unsigned)plain, (unsigned)jumped);
         failures += plain != 2 || jumped != 6;
      }

      cpu_harness_set_frame_hook(frame_end);
      p = returns_to(KSEG0_CODE + (uint32_t)p.count * 4);
      emit(&p, mips_eret());
      failures += frames_end(e, "returns to itself", &p, 0);

      /* At half a tick an instruction, every second round moves Count. */
      count_per_op = 1;
      count_shift = 1;
      failures += frames_end(e, "returns to itself, half a tick an instruction", &p, 0);
      count_per_op = COUNT_PER_OP_DEFAULT;
      count_shift = 0;

      p.count = 0;
      emit(&p, BREAK);
      emit(&p, mips_nop());
      failures += frames_end(e, "alone at the general vector", &p, 0x80000180u);

      p.count = 0;
      emit(&p, SW_UNMAPPED);
      emit(&p, mips_nop());
      failures += frames_end(e, "alone at the refill vector", &p, 0x80000000u);
   }
   return failures != 0;
}
