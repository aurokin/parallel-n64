/* Hardware DPC_CLOCK advances at 4:3 relative to COP0 Count, even with
 * freeze set (n64-systemtest "RSP Timing: Clock CPU vs RDP"). Cover the
 * CPU sequence that divides a zero busy counter by the elapsed RDP clock,
 * with the same DIV.D encoding, FR=0, FS=1 and Invalid enabled. */
#include <inttypes.h>
#include <stdio.h>

#include "support/cpu_harness.h"

#define DPC_STATUS_OFFSET 0x0c
#define DPC_CLOCK_OFFSET 0x10

static int run(enum cpu_engine engine)
{
   struct mips_program handler = {0}, program = {0};
   uint32_t first, second, after_count_write;
   uint64_t result;
   unsigned i;

   emit(&handler, mips_mfc0(S7, 13));
   emit_stop(&handler);
   cpu_harness_load(0x180, handler.words, handler.count);

   emit_li(&program, T0, 0x30000000); /* CU0, CU1, FR=0, interrupts masked */
   emit(&program, mips_mtc0(T0, 12));
   emit_li(&program, T0, 0x01000800); /* FS and Invalid enable */
   emit(&program, 0x44c8f800);        /* CTC1 t0, FCSR */
   emit(&program, mips_lui(T1, 0xa410));
   emit(&program, mips_addiu(T0, R0, 0x208)); /* clear clock and set freeze */
   emit(&program, mips_sw(T0, DPC_STATUS_OFFSET, T1));
   emit(&program, mips_lw(S0, DPC_CLOCK_OFFSET, T1));
   for (i = 0; i < 8; ++i)
      emit(&program, mips_nop());
   emit(&program, mips_lw(S1, DPC_CLOCK_OFFSET, T1));
   emit(&program, mips_lui(T0, 0x4321));
   emit(&program, mips_mtc0(T0, 9));  /* Count's new value is unrelated to elapsed time. */
   emit(&program, mips_lw(S2, DPC_CLOCK_OFFSET, T1));
   emit(&program, 0x44801000 | (S1 << 16)); /* MTC1 s1, f2 */
   emit(&program, 0x468010a1);              /* CVT.D.W f2, f2 */
   emit(&program, 0x44a00000);              /* DMTC1 zero, f0 */
   emit(&program, 0x46220003);              /* DIV.D f0, f0, f2 */
   emit(&program, 0x44200000 | (S3 << 16)); /* DMFC1 s3, f0 */
   emit(&program, 0x4440f800 | (S4 << 16)); /* CFC1 s4, FCSR */
   emit_stop(&program);

   if (!cpu_harness_run(engine, program.words, program.count, 0x1000))
   {
      printf("%s: program did not stop\n", cpu_engine_names[engine]);
      return 1;
   }
   first = (uint32_t)cpu_harness_gpr(S0);
   second = (uint32_t)cpu_harness_gpr(S1);
   after_count_write = (uint32_t)cpu_harness_gpr(S2);
   result = cpu_harness_gpr(S3);
   if (second - first != 24 || after_count_write < second ||
       after_count_write - second > 8 || result != 0 ||
       cpu_harness_gpr(S4) != 0x01000800 || cpu_harness_gpr(S7) != 0)
   {
      printf("%s: clock %" PRIu32 " -> %" PRIu32 " -> %" PRIu32
             ", DIV.D result %#" PRIx64 ", FCSR %#" PRIx64 ", Cause %#" PRIx64 "\n",
             cpu_engine_names[engine], first, second, after_count_write,
             result, cpu_harness_gpr(S4), cpu_harness_gpr(S7));
      return 1;
   }
   printf("%s: clock %" PRIu32 " -> %" PRIu32 " -> %" PRIu32 ", DIV.D succeeded\n",
          cpu_engine_names[engine], first, second, after_count_write);
   return 0;
}

int main(void)
{
   int failures = 0;
   for (enum cpu_engine engine = ENGINE_PURE; engine <= ENGINE_DYNAREC; ++engine)
      failures += run(engine);
   return failures ? 1 : 0;
}
