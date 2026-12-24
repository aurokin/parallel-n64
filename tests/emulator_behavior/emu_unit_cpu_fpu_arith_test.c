/* COP1 arithmetic and conversions: the result (or none), FCSR's cause and
 * flag bits and the floating-point exception, per operand and result class,
 * on all three engines. Expectations follow ares ares/n64/cpu/
 * interpreter-fpu.cpp (named per row group) and the hardware-verified
 * n64-systemtest tables (src/tests/cop1/mod.rs; rows marked "ST" are taken
 * from them):
 * - every operation clears the causes first (fpuCheckStart);
 * - a quiet NaN (top mantissa bit clear on the VR4300) or a subnormal operand
 *   is an unimplemented operation (cause E, exception always); a signaling
 *   NaN is an invalid operation with the canonical NaN 0x7FBFFFFF/
 *   0x7FF7FFFFFFFFFFFF as result (fpuCheckInputs, fpuCheckInput);
 * - otherwise the IEEE conditions of the operation set their causes; an
 *   enabled one takes the exception with fd and every flag unchanged (rows
 *   marked "Accu64": its tests 1802 to 1828, which a console passes);
 *   without one each sets its flag (checkFPUExceptions, fpeInexact...);
 * - a tiny result is unimplemented unless FS is set and neither underflow
 *   nor inexact is enabled; then it is flushed (to 0, or to the smallest
 *   normal when rounding away from zero) with underflow and inexact
 *   (fpuCheckOutput, fpuFlushResult);
 * - tininess is decided after rounding (Accu64 1817);
 * - a W result is sign-extended to 64 bits (Accu64 1805);
 * - conversions to an integer are unimplemented for subnormals, infinities,
 *   NaNs, values outside (-2^53, 2^53) (L) and values that round to a number
 *   outside [-2^31, 2^31) (W) (fpuCheckInputConv, CHECK_FPE_CONV; Accu64 1828);
 *   CVT.S.L/CVT.D.L outside [-2^55, 2^55) (FCVT_S_L).
 * The handler records FCSR (s3), counts entries (s7), clears FCSR and skips
 * the instruction. fd is preset to 0xDEADBEEF_DEADBEEF. The core's own count
 * of delivered faults must agree. */
#include <stdio.h>

#include "r4300/exception.h"
#include "support/cpu_harness.h"

#define CODE 0x00001000u

enum { S = 16, D = 17, W = 20, L = 21 };
enum { F_ADD = 0, F_SUB = 1, F_MUL = 2, F_DIV = 3, F_SQRT = 4, F_ABS = 5, F_NEG = 7,
       F_ROUND_L = 8, F_TRUNC_L = 9, F_CEIL_L = 10, F_FLOOR_L = 11,
       F_ROUND_W = 12, F_TRUNC_W = 13, F_CEIL_W = 14, F_FLOOR_W = 15,
       F_CVT_S = 32, F_CVT_D = 33, F_CVT_W = 36, F_CVT_L = 37 };

/* FCSR bits. */
#define RZ 1u
#define RP 2u
#define RM 3u
#define FS 0x1000000u
#define EI 0x80u
#define EU 0x100u
#define EO 0x200u
#define EZ 0x400u
#define EV 0x800u
#define CI 0x1000u
#define CU 0x2000u
#define CO 0x4000u
#define CZ 0x8000u
#define CV 0x10000u
#define CE 0x20000u
#define FI 0x4u
#define FU 0x8u
#define FO 0x10u
#define FZ 0x20u
#define FV 0x40u
#define UNTOUCHED UINT64_C(0xDEADBEEFDEADBEEF)

struct vector
{
   const char *name;
   unsigned fmt, funct;
   uint64_t fs, ft;
   uint32_t fcsr;        /* before */
   int exception;
   uint64_t fd;          /* after (UNTOUCHED when the exception is taken) */
   uint32_t fcsr_after;  /* in the handler when the exception is taken */
};

static const struct vector vectors[] = {
   /* FADD_S/FSUB_S/FMUL_S/FDIV_S, FSQRT_S: host IEEE conditions. */
   { "ADD.S 1+2 exact", S, F_ADD, 0x3F800000, 0x40000000, 0, 0, 0x40400000, 0 },
   { "ADD.S 1+2^-30 inexact (ST: -1e15 + -5e-20)", S, F_ADD, 0x3F800000, 0x30800000, 0, 0, 0x3F800000, CI | FI },
   { "ADD.S 1+2^-30 inexact, causes cleared first", S, F_ADD, 0x3F800000, 0x30800000, CZ | CO, 0, 0x3F800000, CI | FI },
   { "ADD.S 1+2^-30 with Inexact enabled", S, F_ADD, 0x3F800000, 0x30800000, EI, 1, UNTOUCHED, EI | CI },
   { "ADD.S 1+2^-30 toward zero", S, F_ADD, 0x3F800000, 0x30800000, RZ, 0, 0x3F800000, RZ | CI | FI },
   { "ADD.S 1+2^-30 toward +inf", S, F_ADD, 0x3F800000, 0x30800000, RP, 0, 0x3F800001, RP | CI | FI },
   { "ADD.S max+max overflow", S, F_ADD, 0x7F7FFFFF, 0x7F7FFFFF, 0, 0, 0x7F800000, CO | CI | FO | FI },
   { "ADD.S max+max overflow toward zero", S, F_ADD, 0x7F7FFFFF, 0x7F7FFFFF, RZ, 0, 0x7F7FFFFF, RZ | CO | CI | FO | FI },
   { "ADD.S max+max with only Overflow enabled (Accu64)", S, F_ADD, 0x7F7FFFFF, 0x7F7FFFFF, EO | FU, 1, UNTOUCHED, EO | CO | CI | FU },
   { "ADD.S max+max with only Inexact enabled (Accu64)", S, F_ADD, 0x7F7FFFFF, 0x7F7FFFFF, EI, 1, UNTOUCHED, EI | CO | CI },
   { "DIV.S 1/0", S, F_DIV, 0x3F800000, 0x00000000, 0, 0, 0x7F800000, CZ | FZ },
   { "DIV.S 1/0 with Divide-by-zero enabled", S, F_DIV, 0x3F800000, 0x00000000, EZ, 1, UNTOUCHED, EZ | CZ },
   { "DIV.S 0/0 invalid (ST: -0/0)", S, F_DIV, 0x80000000, 0x00000000, 0, 0, 0x7FBFFFFF, CV | FV },
   { "DIV.S 0/0 with Invalid enabled", S, F_DIV, 0x00000000, 0x00000000, EV, 1, UNTOUCHED, EV | CV },
   { "MUL.S -0*0 (ST)", S, F_MUL, 0x80000000, 0x00000000, 0, 0, 0x80000000, 0 },
   { "MUL.S subnormal operand", S, F_MUL, 0x00000001, 0x3F800000, 0, 1, UNTOUCHED, CE },
   { "ADD.S quiet NaN operand", S, F_ADD, 0x7F800001, 0x3F800000, 0, 1, UNTOUCHED, CE },
   { "ADD.S signaling NaN operand", S, F_ADD, 0x7FC00000, 0x3F800000, 0, 0, 0x7FBFFFFF, CV | FV },
   { "ADD.S signaling NaN operand, Invalid enabled", S, F_ADD, 0x3F800000, 0x7FC00000, EV, 1, UNTOUCHED, EV | CV },
   /* fpuCheckOutput / fpuFlushResult. */
   { "MUL.S 2^-100*2^-100 underflow", S, F_MUL, 0x0D800000, 0x0D800000, 0, 1, UNTOUCHED, CE },
   { "MUL.S 2^-100*2^-100 underflow, FS", S, F_MUL, 0x0D800000, 0x0D800000, FS, 0, 0x00000000, FS | CU | CI | FU | FI },
   { "MUL.S underflow, FS with Underflow enabled", S, F_MUL, 0x0D800000, 0x0D800000, FS | EU, 1, UNTOUCHED, FS | EU | CE },
   { "MUL.S underflow, FS with Inexact enabled", S, F_MUL, 0x0D800000, 0x0D800000, FS | EI, 1, UNTOUCHED, FS | EI | CE },
   { "MUL.S rounds up to the smallest normal", S, F_MUL, 0x00800001, 0x3F7FFFFE, 0, 0, 0x00800000, CI | FI },
   { "MUL.S rounds up to the smallest normal only as a subnormal", S, F_MUL, 0x00FFFFFF, 0x3F000000, 0, 1, UNTOUCHED, CE },
   { "MUL.D rounds up to the smallest normal", D, F_MUL, UINT64_C(0x0010000000000001), UINT64_C(0xBFEFFFFFFFFFFFFE), 0, 0, UINT64_C(0x8010000000000000), CI | FI },
   { "SUB.S exact subnormal result", S, F_SUB, 0x00800001, 0x00800000, 0, 1, UNTOUCHED, CE },
   { "SUB.S exact subnormal result, FS", S, F_SUB, 0x00800001, 0x00800000, FS, 0, 0x00000000, FS | CU | CI | FU | FI },
   { "SUB.S exact subnormal result, FS toward +inf", S, F_SUB, 0x00800001, 0x00800000, FS | RP, 0, 0x00800000, FS | RP | CU | CI | FU | FI },
   { "SUB.S negative subnormal result, FS toward -inf", S, F_SUB, 0x00800000, 0x00800001, FS | RM, 0, 0x80800000, FS | RM | CU | CI | FU | FI },
   { "SQRT.S 4", S, F_SQRT, 0x40800000, 0, 0, 0, 0x40000000, 0 },
   { "SQRT.S -1 invalid", S, F_SQRT, 0xBF800000, 0, 0, 0, 0x7FBFFFFF, CV | FV },
   { "SQRT.S -0", S, F_SQRT, 0x80000000, 0, 0, 0, 0x80000000, 0 },
   /* FABS_S/FNEG_S check their operand like arithmetic. */
   { "ABS.S -0", S, F_ABS, 0x80000000, 0, CI, 0, 0x00000000, 0 },
   { "ABS.S signaling NaN", S, F_ABS, 0xFFC00000, 0, 0, 0, 0x7FBFFFFF, CV | FV },
   { "NEG.S subnormal", S, F_NEG, 0x00000001, 0, 0, 1, UNTOUCHED, CE },
   { "NEG.S 1.5", S, F_NEG, 0x3FC00000, 0, 0, 0, 0xBFC00000, 0 },
   /* Double precision. */
   { "ADD.D 1+2^-60 inexact", D, F_ADD, UINT64_C(0x3FF0000000000000), UINT64_C(0x3C30000000000000), 0, 0, UINT64_C(0x3FF0000000000000), CI | FI },
   { "ADD.D -1.6e308+-8e307 overflow (ST)", D, F_ADD, UINT64_C(0xFFEC7B1F3CAC7433), UINT64_C(0xFFDC7B1F3CAC7433), 0, 0, UINT64_C(0xFFF0000000000000), CO | CI | FO | FI },
   { "DIV.D 0/0 invalid", D, F_DIV, 0, 0, 0, 0, UINT64_C(0x7FF7FFFFFFFFFFFF), CV | FV },
   { "MUL.D subnormal operand", D, F_MUL, 1, UINT64_C(0x3FF0000000000000), 0, 1, UNTOUCHED, CE },
   /* FCVT_S_D, FCVT_D_S. */
   { "CVT.S.D 1/3 inexact", D, F_CVT_S, UINT64_C(0x3FD5555555555555), 0, 0, 0, 0x3EAAAAAB, CI | FI },
   { "CVT.S.D 1e300 overflow", D, F_CVT_S, UINT64_C(0x7E37E43C8800759C), 0, 0, 0, 0x7F800000, CO | CI | FO | FI },
   { "CVT.S.D rounds up to the smallest normal (Accu64)", D, F_CVT_S, UINT64_C(0x380FFFFFF0000000), 0, 0, 0, 0x00800000, CI | FI },
   { "CVT.S.D rounds up to the smallest normal only as a subnormal", D, F_CVT_S, UINT64_C(0x380FFFFFE0000000), 0, 0, 1, UNTOUCHED, CE },
   { "CVT.D.S 1.5", S, F_CVT_D, 0x3FC00000, 0, 0, 0, UINT64_C(0x3FF8000000000000), 0 },
   { "CVT.D.S subnormal", S, F_CVT_D, 0x00000001, 0, 0, 1, UNTOUCHED, CE },
   /* FCVT_S_W, FCVT_D_L. */
   { "CVT.S.W 16777217 inexact", W, F_CVT_S, 16777217, 0, 0, 0, 0x4B800000, CI | FI },
   { "CVT.S.W 3", W, F_CVT_S, 3, 0, 0, 0, 0x40400000, 0 },
   { "CVT.D.L 2^55 unimplemented", L, F_CVT_D, UINT64_C(0x0080000000000000), 0, 0, 1, UNTOUCHED, CE },
   { "CVT.D.L 2^55-1 inexact", L, F_CVT_D, UINT64_C(0x007FFFFFFFFFFFFF), 0, 0, 0, UINT64_C(0x4360000000000000), CI | FI },
   /* Conversions to integers. */
   { "TRUNC.W.S 2.5", S, F_TRUNC_W, 0x40200000, 0, 0, 0, 2, CI | FI },
   { "ROUND.W.S 2.5 (to even)", S, F_ROUND_W, 0x40200000, 0, 0, 0, 2, CI | FI },
   { "ROUND.W.S 3.5", S, F_ROUND_W, 0x40600000, 0, 0, 0, 4, CI | FI },
   { "CEIL.W.S 2.1", S, F_CEIL_W, 0x40066666, 0, 0, 0, 3, CI | FI },
   { "FLOOR.W.S -2.1", S, F_FLOOR_W, 0xC0066666, 0, 0, 0, UINT64_C(0xFFFFFFFFFFFFFFFD), CI | FI },
   { "CVT.W.S 2.5 toward +inf", S, F_CVT_W, 0x40200000, 0, RP, 0, 3, RP | CI | FI },
   { "CVT.W.S 2.0 exact", S, F_CVT_W, 0x40000000, 0, 0, 0, 2, 0 },
   { "TRUNC.W.S 2.5 with Inexact enabled", S, F_TRUNC_W, 0x40200000, 0, EI, 1, UNTOUCHED, EI | CI },
   { "TRUNC.W.S 2^31 unimplemented", S, F_TRUNC_W, 0x4F000000, 0, 0, 1, UNTOUCHED, CE },
   { "TRUNC.W.S -2^31", S, F_TRUNC_W, 0xCF000000, 0, 0, 0, UINT64_C(0xFFFFFFFF80000000), 0 },
   { "TRUNC.W.S infinity", S, F_TRUNC_W, 0x7F800000, 0, 0, 1, UNTOUCHED, CE },
   { "TRUNC.W.S signaling NaN", S, F_TRUNC_W, 0x7FC00000, 0, 0, 1, UNTOUCHED, CE },
   { "TRUNC.W.D 2147483647.9", D, F_TRUNC_W, UINT64_C(0x41DFFFFFFFF9999A), 0, 0, 0, 0x7FFFFFFF, CI | FI },
   { "ROUND.W.D 2147483647.6 rounds out of range", D, F_ROUND_W, UINT64_C(0x41DFFFFFFFE66666), 0, 0, 1, UNTOUCHED, CE },
   { "CVT.W.D -2147483648.5 rounds into range (Accu64)", D, F_CVT_W, UINT64_C(0xC1E0000000100000), 0, 0, 0, UINT64_C(0xFFFFFFFF80000000), CI | FI },
   { "FLOOR.W.D -2147483648.5 rounds out of range (Accu64)", D, F_FLOOR_W, UINT64_C(0xC1E0000000100000), 0, 0, 1, UNTOUCHED, CE },
   { "TRUNC.W.D -2147483649 unimplemented (Accu64)", D, F_TRUNC_W, UINT64_C(0xC1E0000000200000), 0, 0, 1, UNTOUCHED, CE },
   { "CVT.W.D largest double unimplemented (Accu64)", D, F_CVT_W, UINT64_C(0x7FEFFFFFFFFFFFFF), 0, 0, 1, UNTOUCHED, CE },
   { "TRUNC.L.D 2^53 unimplemented", D, F_TRUNC_L, UINT64_C(0x4340000000000000), 0, 0, 1, UNTOUCHED, CE },
   { "TRUNC.L.D 2^53-1", D, F_TRUNC_L, UINT64_C(0x433FFFFFFFFFFFFF), 0, 0, 0, UINT64_C(0x1FFFFFFFFFFFFF), 0 },
   { "TRUNC.L.S 1.5", S, F_TRUNC_L, 0x3FC00000, 0, 0, 0, 1, CI | FI },
};

static uint32_t mips_ctc1(unsigned rt, unsigned rd) { return 0x44C00000u | (rt << 16) | (rd << 11); }
static uint32_t mips_cfc1(unsigned rt, unsigned rd) { return 0x44400000u | (rt << 16) | (rd << 11); }
static uint32_t mips_dmtc1(unsigned rt, unsigned fs) { return 0x44A00000u | (rt << 16) | (fs << 11); }
static uint32_t mips_dmfc1(unsigned rt, unsigned fs) { return 0x44200000u | (rt << 16) | (fs << 11); }

static void load_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_addiu(S7, S7, 1));
   emit(&h, mips_cfc1(S3, 31));
   emit(&h, mips_ctc1(R0, 31));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_addiu(K1, K1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static int run(enum cpu_engine e, const struct vector *v)
{
   struct mips_program p;
   uint64_t fd, fcsr, causes = 0;
   uint32_t op_at;
   unsigned i;
   const int to_word = v->funct >= F_ROUND_W && v->funct <= F_FLOOR_W ? 1 : v->funct == F_CVT_W;
   const int to_single = v->funct == F_CVT_S || (v->fmt == S && v->funct < F_ROUND_L);
   p.count = 0;
   emit_li(&p, T0, 0x34000000u);        /* CU0 | CU1 | FR */
   emit(&p, mips_mtc0(T0, 12));
   emit_li(&p, T0, v->fcsr);
   emit(&p, mips_ctc1(T0, 31));
   emit(&p, mips_dmtc1(T1, 2));
   emit(&p, mips_dmtc1(T2, 4));
   emit(&p, mips_dmtc1(T3, 6));
   op_at = CODE + p.count * 4;
   emit(&p, 0x44000000u | (v->fmt << 21) | (4u << 16) | (2u << 11) | (6u << 6) | v->funct);
   emit(&p, mips_cfc1(S0, 31));
   emit(&p, mips_dmfc1(S1, 6));
   emit_stop(&p);
   load_handler();
   cpu_harness_set_gpr(T1, v->fs);
   cpu_harness_set_gpr(T2, v->ft);
   cpu_harness_set_gpr(T3, UNTOUCHED);
   guest_faults_init();
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], v->name);
      return 1;
   }
   fd = cpu_harness_gpr(S1);
   fcsr = v->exception ? cpu_harness_gpr(S3) : cpu_harness_gpr(S0);
   /* 32-bit results clear the upper half (see cpu_fpu_fr_mode). */
   if (!v->exception && (to_word || to_single))
      fd &= UINT64_C(0xFFFFFFFFFFFFFFFF);
   if ((int)cpu_harness_gpr(S7) != v->exception || fd != v->fd || (uint32_t)fcsr != v->fcsr_after) {
      printf("FAIL %-18s %s: %llu exceptions (want %d), fd 0x%016llx (want 0x%016llx), FCSR 0x%08x (want 0x%08x)\n",
             cpu_engine_names[e], v->name, (unsigned long long)cpu_harness_gpr(S7), v->exception,
             (unsigned long long)fd, (unsigned long long)v->fd, (uint32_t)fcsr, v->fcsr_after);
      return 1;
   }
   /* The session's fault count (exception.h) sees the same exception, with
    * the enabled causes FCSR names, at the operation's own address. */
   for (i = 0; i < 6; ++i)
      causes |= (guest_faults.fpu_cause[i] ? UINT64_C(1) : 0) << i;
   if (guest_faults.fpu != (uint64_t)v->exception || guest_faults.address_error || guest_faults.reserved_instruction
         || (v->exception && ((guest_faults.first_pc & 0x1FFFFFFFu) != op_at || guest_faults.first_fcr31 != v->fcsr_after
               || causes != ((v->fcsr_after >> 12) & (((v->fcsr_after >> 7) & 0x1F) | 0x20))))) {
      printf("FAIL %-18s %s: fault count %llu, causes 0x%02llx, first at 0x%08x (operation at 0x%08x)\n",
             cpu_engine_names[e], v->name, (unsigned long long)guest_faults.fpu, (unsigned long long)causes,
             guest_faults.first_pc, op_at);
      return 1;
   }
   return 0;
}

int main(void)
{
   enum cpu_engine e;
   size_t i;
   int failures = 0;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e) {
      int before = failures;
      for (i = 0; i < sizeof(vectors) / sizeof(vectors[0]); ++i)
         failures += run(e, &vectors[i]);
      if (failures == before)
         printf("ok   %-18s %u vectors\n", cpu_engine_names[e], (unsigned)(sizeof(vectors) / sizeof(vectors[0])));
   }
   return failures ? 1 : 0;
}
