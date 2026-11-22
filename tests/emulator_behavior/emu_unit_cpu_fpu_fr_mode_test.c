/* The FPU register file under Status.FR (ares cpu/interpreter-fpu.cpp fgr_t,
 * fgr_s, fgr_d; n64-systemtest cop1/full_vs_half_mode.rs):
 * - the file is always 32 64-bit registers; changing FR moves nothing;
 * - a 32-bit result (S or W format) clears bits 63:32 of fd;
 * - with FR=0 a 32-bit transfer to an odd register reaches the upper half of
 *   the even one, a 64-bit transfer or a D/L-format fs the even register, an
 *   S/W-format fs the lower half of the even register (its low index bit is
 *   ignored), while ft and fd name the register itself, so a result to an odd
 *   fd lands in the odd register FR=0 code cannot otherwise see.
 * One program checks each point and stores the results in s0-s5. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u

static int failures;

static uint32_t mips_dmtc1(unsigned rt, unsigned fs) { return 0x44A00000u | (rt << 16) | (fs << 11); }
static uint32_t mips_dmfc1(unsigned rt, unsigned fs) { return 0x44200000u | (rt << 16) | (fs << 11); }
static uint32_t mips_mtc1(unsigned rt, unsigned fs) { return 0x44800000u | (rt << 16) | (fs << 11); }
static uint32_t mips_mfc1(unsigned rt, unsigned fs) { return 0x44000000u | (rt << 16) | (fs << 11); }
static uint32_t mips_cfc1(unsigned rt, unsigned rd) { return 0x44400000u | (rt << 16) | (rd << 11); }
static uint32_t mips_add_s(unsigned fd, unsigned fs, unsigned ft) { return 0x46000000u | (ft << 16) | (fs << 11) | (fd << 6); }
static uint32_t mips_c_eq_s(unsigned fs, unsigned ft) { return 0x46000032u | (ft << 16) | (fs << 11); }

static void check(enum cpu_engine e, const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %-18s %s: 0x%016llx, want 0x%016llx\n", cpu_engine_names[e], what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], what);
}

static void run(enum cpu_engine e)
{
   const uint64_t a = UINT64_C(0x0000111122223333), b = UINT64_C(0x4444555566667777);
   struct mips_program p;
   p.count = 0;
   emit_li(&p, T0, 0x34000000u);            /* CU0 | CU1 | FR */
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_dmtc1(A0, 0));
   emit(&p, mips_dmtc1(A1, 1));
   emit(&p, mips_dmtc1(A2, 2));             /* 1.5f under garbage */
   emit(&p, mips_add_s(3, 2, 2));
   emit(&p, mips_dmfc1(S0, 3));
   emit_li(&p, T0, 0x30000000u);            /* FR=0 */
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_dmfc1(S1, 0));
   emit(&p, mips_mfc1(S2, 1));
   emit(&p, mips_add_s(1, 2, 2));           /* odd fd: register 1 itself */
   emit(&p, mips_mfc1(S3, 1));
   emit_li(&p, T1, 0x3F800000u);            /* 1.0f */
   emit_li(&p, T2, 0x40000000u);            /* 2.0f */
   emit(&p, mips_mtc1(T1, 0));
   emit(&p, mips_mtc1(T2, 1));              /* upper half of register 0 */
   emit(&p, mips_mtc1(T1, 2));
   emit(&p, mips_c_eq_s(1, 2));             /* fs 1 reads register 0's lower half */
   emit(&p, mips_cfc1(S4, 31));
   emit_li(&p, T0, 0x34000000u);            /* back to FR=1 */
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_dmfc1(S5, 1));
   emit_stop(&p);
   cpu_harness_set_gpr(A0, a);
   cpu_harness_set_gpr(A1, b);
   cpu_harness_set_gpr(A2, UINT64_C(0xAAAAAAAA3FC00000));
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s did not stop\n", cpu_engine_names[e]);
      failures++;
      return;
   }
   check(e, "FR=1 ADD.S clears bits 63:32", cpu_harness_gpr(S0), UINT64_C(0x40400000));
   check(e, "FR 1->0 keeps register 0 (DMFC1)", cpu_harness_gpr(S1), a);
   check(e, "FR=0 MFC1 of odd register 1 = upper half of register 0", cpu_harness_gpr(S2), UINT64_C(0x1111));
   check(e, "FR=0 ADD.S to odd fd leaves the pair alone", cpu_harness_gpr(S3), UINT64_C(0x1111));
   check(e, "FR=0 C.EQ.S with odd fs compares the even lower half", (cpu_harness_gpr(S4) >> 23) & 1, 1);
   check(e, "FR 0->1: register 1 holds the FR=0 result", cpu_harness_gpr(S5), UINT64_C(0x40400000));
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
      run(e);
   return failures ? 1 : 0;
}
