/* A hard reset zeroes RDRAM, so no code decoded before it may run after it.
 * Program A calls a routine at ROUTINE (v0 = 1), then asks for a reset,
 * which runs reset_hard inside the store, as gen_interrupt runs it inside
 * the CPU. Program B, the cartridge's boot code after the reset, writes only
 * `jr ra; nop` 64 bytes into the zeroed routine (far from the words A
 * decoded, so no store near them reports them), sets v0 = 7 and calls the
 * routine. Run as zeroed RDRAM, the routine is NOPs up to the `jr ra`: v0
 * stays 7. Run from A's code, it is 1.
 *
 * The block JIT is run by name with its configured source check
 * (bjit_config.verify). The check would hide the missing drop, so the
 * .bjit_noverify variant turns it off. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "r4300/reset.h"

#define CODE    0x00001000u
#define ROUTINE 0x00002000u

static int failures;
static struct mips_program program_b;

static void reset_into_b(void)
{
   cpu_harness_set_boot(program_b.words, program_b.count);
   reset_hard();
   cpu_harness_install_handlers();
}

static void build_a(struct mips_program *p)
{
   const uint32_t routine[] = { mips_addiu(V0, R0, 1), mips_jr(RA), mips_nop() };
   cpu_harness_load(ROUTINE, routine, 3);
   p->count = 0;
   emit(p, mips_jal(0x80000000u | ROUTINE));
   emit(p, mips_nop());
   emit(p, mips_lui(K0, CPU_HARNESS_HOOK >> 16));
   emit(p, mips_sw(R0, 0, K0));
   emit(p, mips_beq(R0, R0, -1));               /* wait for the reset */
   emit(p, mips_nop());
}

static void build_b(struct mips_program *p)
{
   p->count = 0;
   emit_li(p, S0, 0x80000000u | ROUTINE);
   emit_li(p, T0, mips_jr(RA));
   emit(p, mips_sw(T0, 0x40, S0));
   emit(p, mips_sw(R0, 0x44, S0));
   emit(p, mips_addiu(V0, R0, 7));
   emit(p, mips_jalr(RA, S0));
   emit(p, mips_nop());
   emit_stop(p);
}

int main(void)
{
   static const enum cpu_engine engines[] = {
      ENGINE_PURE, ENGINE_CACHED, ENGINE_DYNAREC, ENGINE_BLOCK_JIT };
   struct mips_program a;
   unsigned i;

   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_claim_block_jit_variant();
   build_b(&program_b);
   cpu_harness_set_hook(reset_into_b);
   for (i = 0; i < sizeof(engines) / sizeof(engines[0]); ++i) {
      const enum cpu_engine e = engines[i];
      int ran;
      build_a(&a);
      ran = cpu_harness_run(e, a.words, a.count, CODE);
      if (!ran || cpu_harness_gpr(V0) != 7) {
         printf("FAIL %-18s %s v0=%llu want 7\n", cpu_engine_names[e], ran ? "" : "did not stop,",
                (unsigned long long)cpu_harness_gpr(V0));
         failures++;
      } else
         printf("ok   %-18s\n", cpu_engine_names[e]);
   }
   return failures ? 1 : 0;
}
