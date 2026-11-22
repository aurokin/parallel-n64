/* FPU compares with NaN operands (ares cpu/interpreter-fpu.cpp XORDERED and
 * snan; n64-systemtest cop1/compares.rs). The VR4300 marks a signaling NaN
 * with the top mantissa bit SET (0x7FC00000 single, 0x7FF8... double); one
 * with it clear (0x7FBFFFFF) is quiet. A signaling NaN operand raises Invalid
 * Operation in every compare, any NaN does in the signaling compares C.SF to
 * C.NGT; then the cause bit (16) and, with Invalid disabled, the flag bit (6)
 * are set and the condition gets the unordered result (true for UN, UEQ, ULT,
 * ULE, NGLE, NGL, NGE, NGT). With Invalid enabled (bit 11) the compare takes a
 * floating-point exception and leaves the condition unchanged. Ordered
 * operands give the relation and raise nothing. */
#include <stdio.h>

#include "support/cpu_harness.h"

#define CODE 0x00001000u

static int failures;

static uint32_t mips_ctc1(unsigned rt, unsigned rd) { return 0x44C00000u | (rt << 16) | (rd << 11); }
static uint32_t mips_cfc1(unsigned rt, unsigned rd) { return 0x44400000u | (rt << 16) | (rd << 11); }
static uint32_t mips_dmtc1(unsigned rt, unsigned fs) { return 0x44A00000u | (rt << 16) | (fs << 11); }
static uint32_t mips_c(int is_double, unsigned cond, unsigned fs, unsigned ft)
{ return (is_double ? 0x46200030u : 0x46000030u) | (ft << 16) | (fs << 11) | cond; }

static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_addiu(K1, K1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

enum operand { ONE, TWO, QNAN, SNAN };

static uint64_t bits(int is_double, enum operand o)
{
   static const uint64_t s[] = { 0x3F800000u, 0x40000000u, 0x7FBFFFFFu, 0x7FC00000u };
   static const uint64_t d[] = { UINT64_C(0x3FF0000000000000), UINT64_C(0x4000000000000000),
                                 UINT64_C(0x7FF7FFFFFFFFFFFF), UINT64_C(0x7FF8000000000000) };
   return is_double ? d[o] : s[o];
}

static void run(enum cpu_engine e, int is_double, unsigned cond, enum operand a, enum operand b, int enable)
{
   static const char *names[16] = { "F", "UN", "EQ", "UEQ", "OLT", "ULT", "OLE", "ULE",
                                    "SF", "NGLE", "SEQ", "NGL", "LT", "NGE", "LE", "NGT" };
   static const char *operands[4] = { "1", "2", "qNaN", "sNaN" };
   const int nan = a >= QNAN || b >= QNAN;
   const int invalid = a == SNAN || b == SNAN || (nan && (cond & 8));
   const double fa = a == ONE ? 1.0 : 2.0, fb = b == ONE ? 1.0 : 2.0;
   int want_cond = nan ? (int)(cond & 1) : (((cond & 2) && fa == fb) || ((cond & 4) && fa < fb));
   const uint32_t initial = (enable ? 0x800u : 0) | (want_cond ? 0 : 0x800000u); /* condition preset to the opposite */
   const int want_exception = invalid && enable;
   uint32_t want_fcsr, fcsr;
   struct mips_program p;
   char name[64];

   if (want_exception)
      want_cond = !want_cond;
   want_fcsr = (initial & ~0x800000u) | (want_cond ? 0x800000u : 0)
      | (invalid ? 0x10000u : 0) | (invalid && !enable ? 0x40u : 0);
   snprintf(name, sizeof(name), "C.%s.%s %s,%s%s", names[cond], is_double ? "D" : "S",
            operands[a], operands[b], enable ? " (Invalid enabled)" : "");

   p.count = 0;
   emit_li(&p, T0, 0x34000000u);   /* CU0 | CU1 | FR */
   emit(&p, mips_mtc0(T0, 12));
   emit_li(&p, T0, initial);
   emit(&p, mips_ctc1(T0, 31));
   emit(&p, mips_dmtc1(T1, 2));
   emit(&p, mips_dmtc1(T2, 4));
   emit(&p, mips_c(is_double, cond, 2, 4));
   emit(&p, mips_cfc1(S0, 31));
   emit_stop(&p);
   load_handler();
   cpu_harness_set_gpr(T1, bits(is_double, a));
   cpu_harness_set_gpr(T2, bits(is_double, b));
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   fcsr = (uint32_t)cpu_harness_gpr(S0);
   if ((int)cpu_harness_gpr(S7) != want_exception || fcsr != want_fcsr) {
      printf("FAIL %-18s %s: %llu exceptions (want %d), FCSR 0x%08x (want 0x%08x)\n", cpu_engine_names[e],
             name, (unsigned long long)cpu_harness_gpr(S7), want_exception, fcsr, want_fcsr);
      failures++;
   }
}

int main(void)
{
   enum cpu_engine e;
   int is_double, enable, checked = 0;
   unsigned cond;
   enum operand a, b;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      const int before = failures;
      for (is_double = 0; is_double < 2; ++is_double)
         for (cond = 0; cond < 16; ++cond)
            for (a = ONE; a <= SNAN; ++a)
               for (b = ONE; b <= SNAN; b = (enum operand)(b + 1))
                  for (enable = 0; enable < 2; ++enable, ++checked)
                     run(e, is_double, cond, a, b, enable);
      if (failures == before)
         printf("ok   %-18s all compares\n", cpu_engine_names[e]);
   }
   printf("%d cases\n", checked);
   return failures ? 1 : 0;
}
