/* An interrupt exception writes Cause.CE like every other exception: 0, as
 * only coprocessor-unusable exceptions name a coprocessor there (ares
 * cpu/exceptions.cpp trigger() writes coprocessorError on every entry,
 * interrupt() passes 0). The program first takes a COP2-unusable exception
 * (MFC2 with CU2 clear: CE = 2), as n64-systemtest's preset_cause_to_copindex2
 * does, then raises software interrupt 0 through MTC0 Cause. The handler
 * keeps the unusable exception's Cause in s3 and skips the MFC2, keeps the
 * interrupt's Cause in s2 and clears the request. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define STATUS_BASE 0x24000000u /* CU0 | FR, CU2 clear */

static int failures;

static uint32_t mips_andi(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0C, rs, rt, imm); }
static uint32_t mips_xori(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0E, rs, rt, imm); }

static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_mfc0(K0, 13));
   emit(&h, mips_andi(K1, K0, 0x7C));
   emit(&h, mips_xori(K1, K1, 11 << 2));
   emit(&h, mips_bne(K1, R0, 6));          /* not CpU: to the interrupt part */
   emit(&h, mips_nop());
   emit(&h, mips_or(S3, K0, R0));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_addiu(K1, K1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   emit(&h, mips_or(S2, K0, R0));          /* interrupt */
   emit(&h, mips_mtc0(R0, 13));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static void run(enum cpu_engine e)
{
   struct mips_program p;
   uint64_t unusable, interrupt;
   p.count = 0;
   emit_li(&p, T0, STATUS_BASE);
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, 0x48000000u);                   /* MFC2 r0, $0 */
   emit_li(&p, T0, STATUS_BASE | 0x101);    /* IE | IM0 */
   emit_li(&p, T1, 0x100);                  /* IP0 */
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_mtc0(T1, 13));
   emit(&p, mips_nop());
   emit_li(&p, T0, STATUS_BASE);
   emit(&p, mips_mtc0(T0, 12));
   emit_stop(&p);
   load_handler();
   cpu_harness_set_gpr(S2, 0xDEAD);
   cpu_harness_set_gpr(S3, 0xDEAD);
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   unusable = cpu_harness_gpr(S3);
   interrupt = cpu_harness_gpr(S2);
   if (((unusable >> 28) & 3) != 2 || (unusable & 0x7C) != (11 << 2)) {
      printf("FAIL %-18s COP2 unusable Cause 0x%llx (want CE 2, ExcCode 11)\n",
             cpu_engine_names[e], (unsigned long long)unusable);
      failures++;
   } else if ((interrupt & 0xB000007Cu) != 0 || (interrupt & 0x100) == 0) {
      printf("FAIL %-18s interrupt Cause 0x%llx (want IP0 with ExcCode, CE and BD 0)\n",
             cpu_engine_names[e], (unsigned long long)interrupt);
      failures++;
   } else
      printf("ok   %-18s interrupt Cause 0x%llx\n", cpu_engine_names[e], (unsigned long long)interrupt);
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
      run(e);
   return failures ? 1 : 0;
}
