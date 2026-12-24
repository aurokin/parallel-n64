/* A program that starts the largest DMA again and again. At full speed each
 * is done at once inside the store, so a field of such stores used to copy
 * hundreds of gigabytes and the frontend waited minutes for its frame. Frames
 * must go on ending, and every new field must copy again. With the VI set to
 * fields of a few lines, N64 time must still go on: 0x40000 Count ticks. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define TARGET 0x00200000u
#define SP_REGS 0xA4040000u
#define PI_REGS 0xA4600000u

#define VI_V_SYNC 0xA4400018u
#define COUNT 9

static unsigned frames;
static int copied, short_fields;

static void frame_end(void)
{
   ++frames;
   if (short_fields)
   {
      if (cpu_harness_cp0(COUNT) >= 0x40000u)
         cpu_harness_stop();
      return;
   }
   if (frames == 2)
      cpu_harness_write_word(TARGET, 0x5A5A5A5Au);
   if (frames == 3)
   {
      copied = cpu_harness_read_word(TARGET) != 0x5A5A5A5Au;
      cpu_harness_stop();
   }
}

static int storm(enum cpu_engine e, const char *name, uint32_t regs, uint32_t first, uint32_t second,
                 int length_offset, uint32_t length, int to_rdram)
{
   struct mips_program p = {0};
   int ok;
   if (short_fields)
   {
      emit_li(&p, S0, VI_V_SYNC);
      emit(&p, mips_ori(T0, R0, 2));
      emit(&p, mips_sw(T0, 0, S0));
   }
   emit_li(&p, S0, regs);
   emit_li(&p, T0, first);
   emit_li(&p, T1, second);
   emit_li(&p, T2, length);
   emit(&p, mips_sw(T0, 0, S0));
   emit(&p, mips_sw(T1, 4, S0));
   emit(&p, mips_beq(R0, R0, -3));
   emit(&p, mips_sw(T2, (int16_t)length_offset, S0));
   frames = 0;
   copied = 0;
   printf("%s, %s: ", cpu_engine_names[e], name);
   cpu_harness_run(e, p.words, p.count, CODE);
   if (short_fields)
   {
      printf("Count %u after %u frames\n", (unsigned)cpu_harness_cp0(COUNT), frames);
      return cpu_harness_cp0(COUNT) < 0x40000u || frames < 4;
   }
   ok = frames == 3 && (copied || !to_rdram);
   printf("%u frames%s, %s\n", frames, to_rdram ? (copied ? ", copies in each" : ", no copy in the last") : "",
          ok ? "ok" : "FAIL");
   return !ok;
}

int main(void)
{
   static const enum cpu_engine engines[] = { ENGINE_PURE, ENGINE_CACHED, ENGINE_BLOCK_JIT };
   size_t i;
   int failures = 0;
   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_claim_block_jit_variant();
   cpu_harness_set_frame_hook(frame_end);
   for (i = 0; i < sizeof(engines) / sizeof(engines[0]); ++i)
   {
      const enum cpu_engine e = engines[i];
      failures += storm(e, "RDRAM to DMEM", SP_REGS, 0, TARGET, 8, 0x000FFFFFu, 0);
      failures += storm(e, "DMEM to RDRAM", SP_REGS, 0, TARGET, 12, 0x000FFFFFu, 1);
      failures += storm(e, "rows of 8 bytes to RDRAM", SP_REGS, 0, TARGET, 12, 0x000FF007u, 1);
      failures += storm(e, "cartridge to RDRAM", PI_REGS, TARGET, 0x10000000u, 12, 0x00FFFFFFu, 1);
      failures += storm(e, "RDRAM to SRAM", PI_REGS, TARGET, 0x08000000u, 8, 0x00FFFFFFu, 0);
      short_fields = 1;
      failures += storm(e, "with short fields", SP_REGS, 0, TARGET, 12, 0x000FFFFFu, 1);
      short_fields = 0;
   }
   return failures != 0;
}
