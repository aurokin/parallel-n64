/* The frontend writes RDRAM through the pointer from retro_get_memory_data,
 * which reports nothing. Under the libretro layer's contract (libretro.c,
 * frontend_has_rdram) a frontend that changes code that way then calls
 * retro_cheat_reset or retro_cheat_set, which call
 * r4300_frontend_wrote_rdram. Code decoded before must not run after.
 *
 * The program calls a routine (v0 += 1), then waits for a flag word. At the
 * frame end, where the core hands control to the frontend and these calls
 * arrive, the frame hook rewrites the routine's first word straight into
 * RDRAM (v0 += 0x100), makes the call and sets the flag. The program then
 * calls the routine again: v0 = 0x101. The engine is parked inside its wait
 * loop when the code is dropped, which must not disturb the loop either.
 *
 * The block JIT is run by name with its configured source check
 * (bjit_config.verify). The check would hide a missing drop, so the
 * .bjit_noverify variant turns it off. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "r4300/r4300_core.h"

#define CODE    0x00001000u
#define ROUTINE 0x00002000u
#define FLAG    0x00003000u   /* set by the frontend */
#define READY   0x00003004u   /* set by the program once the routine ran */

static int failures;
static int frontend_calls;

static void frontend(void)
{
   if (frontend_calls || !cpu_harness_read_word(READY))
      return;
   frontend_calls++;
   cpu_harness_write_word(ROUTINE, mips_addiu(V0, V0, 0x100));
   r4300_frontend_wrote_rdram();
   cpu_harness_write_word(FLAG, 1);
}

static void build(struct mips_program *p)
{
   const uint32_t routine[] = { mips_addiu(V0, V0, 1), mips_jr(RA), mips_nop() };
   size_t wait;
   cpu_harness_load(ROUTINE, routine, 3);
   p->count = 0;
   emit(p, mips_addiu(V0, R0, 0));
   emit(p, mips_jal(0x80000000u | ROUTINE));
   emit(p, mips_nop());
   emit_li(p, S0, 0x80000000u | FLAG);
   emit(p, mips_addiu(T0, R0, 1));
   emit(p, mips_sw(T0, READY - FLAG, S0));
   wait = emit(p, mips_lw(T0, 0, S0));
   emit(p, mips_beq(T0, R0, (int16_t)(wait - (p->count + 1))));
   emit(p, mips_nop());
   emit(p, mips_jal(0x80000000u | ROUTINE));
   emit(p, mips_nop());
   emit_stop(p);
}

int main(void)
{
   static const enum cpu_engine engines[] = {
      ENGINE_PURE, ENGINE_CACHED, ENGINE_DYNAREC, ENGINE_BLOCK_JIT };
   struct mips_program p;
   unsigned i;

   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_claim_block_jit_variant();
   cpu_harness_set_frame_hook(frontend);
   for (i = 0; i < sizeof(engines) / sizeof(engines[0]); ++i) {
      const enum cpu_engine e = engines[i];
      int ran;
      frontend_calls = 0;
      build(&p);
      ran = cpu_harness_run(e, p.words, p.count, CODE);
      if (!ran || cpu_harness_gpr(V0) != 0x101) {
         printf("FAIL %-18s %s v0=0x%llx want 0x101 (frontend calls %d)\n", cpu_engine_names[e],
                ran ? "" : "did not stop,", (unsigned long long)cpu_harness_gpr(V0), frontend_calls);
         failures++;
      } else
         printf("ok   %-18s\n", cpu_engine_names[e]);
   }
   return failures ? 1 : 0;
}
