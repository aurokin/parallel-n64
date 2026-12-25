/* COP1 arithmetic and conversions (see fpu_ops.h).
 *
 * The rules follow ares (ares/n64/cpu/interpreter-fpu.cpp, cited by function)
 * and the hardware-verified n64-systemtest tables (src/tests/cop1/mod.rs).
 * How each case is decided:
 *
 * - Operand classes are read from the bits, never from host floating point:
 *   zero, normal, infinity, subnormal, and the two NaNs. The VR4300 marks a
 *   signaling NaN with the top mantissa bit SET; with it clear the NaN is
 *   quiet (ares snan()). These classes decide the unimplemented-operation and
 *   invalid-operation cases before any arithmetic is done.
 * - For the remaining operands (zero, normal, infinity) the operation runs on
 *   the host's SSE unit under an MXCSR set here: rounding from FCR31 (or the
 *   conversion's own), every exception masked, flags cleared, no
 *   flush-to-zero and no denormals-are-zero; its flags are read back right
 *   after the one instruction, and the caller's MXCSR is restored. For such
 *   operands the five IEEE 754 flags (invalid, divide-by-zero, overflow,
 *   underflow, inexact) and the correctly rounded result are defined by the
 *   standard, and SSE implements binary32/binary64 exactly in all four
 *   rounding modes, so the flags are those of the operation; ares relies on
 *   the same host flags (checkFPUExceptions). IEEE leaves one choice, whether
 *   a result is tiny before or after rounding. The VR4300 and SSE decide after
 *   (Accu64 1817), AArch64 before; the AArch64 code corrects for it.
 * - Result classes are read from the bits again: a subnormal result and a NaN
 *   result are decided here (fpuCheckOutput), not by the host.
 * - Single-precision add, subtract, multiply and divide of ordinary numbers,
 *   rounded to nearest, do without the host's flags (ordinary_arith_s): most
 *   of what games do, and changing the host's rounding register costs more
 *   than the operation.
 * The core is built with -Ofast; nothing here relies on C floating-point
 * semantics: values move as bits and the arithmetic is inline assembly, or, in
 * ordinary_arith_s, single operations whose operands and results the compiler
 * cannot see through. */
#include <stdint.h>
#include <string.h>

#include "cp1_private.h"
#include "fpu_ops.h"


/* FCR31 fields. Causes, enables and flags share the order I, U, O, Z, V. */
enum
{
   FCSR_RM_MASK = 0x3,
   FCSR_FLAG_SHIFT = 2,
   FCSR_ENABLE_SHIFT = 7,
   FCSR_CAUSE_SHIFT = 12,
   FCSR_CAUSE_MASK = 0x3F000,
   FCSR_CAUSE_E = 0x20000,
   FCSR_FS = 0x01000000
};
enum { EXC_I = 1, EXC_U = 2, EXC_O = 4, EXC_Z = 8, EXC_V = 16 };

enum fpu_class { CLASS_ZERO, CLASS_NORMAL, CLASS_INF, CLASS_SUBNORMAL, CLASS_QNAN, CLASS_SNAN };

/* The NaN the VR4300 writes for an invalid operation (ares fpuCheckOutput). */
#define CANONICAL_NAN_S UINT32_C(0x7FBFFFFF)
#define CANONICAL_NAN_D UINT64_C(0x7FF7FFFFFFFFFFFF)

static enum fpu_class class_s(uint32_t v)
{
   const uint32_t e = (v >> 23) & 0xFF, m = v & 0x7FFFFF;
   if (e == 0)
      return m ? CLASS_SUBNORMAL : CLASS_ZERO;
   if (e == 0xFF)
      return !m ? CLASS_INF : (m & 0x400000) ? CLASS_SNAN : CLASS_QNAN;
   return CLASS_NORMAL;
}

static enum fpu_class class_d(uint64_t v)
{
   const uint64_t e = (v >> 52) & 0x7FF, m = v & UINT64_C(0xFFFFFFFFFFFFF);
   if (e == 0)
      return m ? CLASS_SUBNORMAL : CLASS_ZERO;
   if (e == 0x7FF)
      return !m ? CLASS_INF : (m & UINT64_C(0x8000000000000)) ? CLASS_SNAN : CLASS_QNAN;
   return CLASS_NORMAL;
}

static int is_nan(enum fpu_class c) { return c == CLASS_QNAN || c == CLASS_SNAN; }

/* fpuCheckStart: every operation starts with the causes cleared. */
static void start(void)
{
   FCR31 &= ~(uint32_t)FCSR_CAUSE_MASK;
}

/* fpeUnimplemented: the cause has no enable bit; the exception is always taken. */
static int unimplemented(void)
{
   FCR31 |= FCSR_CAUSE_E;
   return 0;
}

/* Each condition sets its cause. When one of them is enabled the operation
 * takes an exception (nonzero return) and no sticky flag changes, not even
 * that of a condition which is not enabled (Accu64 1802, 1816 and 1825, which
 * a console passes); otherwise each sets its flag. */
static int raise(unsigned conditions)
{
   const unsigned enables = (FCR31 >> FCSR_ENABLE_SHIFT) & 0x1F;
   FCR31 |= (uint32_t)conditions << FCSR_CAUSE_SHIFT;
   if (conditions & enables)
      return 1;
   FCR31 |= (uint32_t)conditions << FCSR_FLAG_SHIFT;
   return 0;
}

static int underflow_traps(void)
{
   /* A tiny result can only be flushed (FS set) when neither underflow nor
    * inexact is enabled; otherwise it is an unimplemented operation (ares
    * checkFPUExceptions and fpuCheckOutput; systemtest test_floating_point:
    * "Underflow is special"). */
   return !(FCR31 & FCSR_FS) || ((FCR31 >> FCSR_ENABLE_SHIFT) & (EXC_U | EXC_I));
}

/* fpuFlushResult: the flushed value of a tiny result of sign `negative`. */
static uint32_t flush_s(int negative)
{
   switch (FCR31 & FCSR_RM_MASK)
   {
      case 2:  return negative ? UINT32_C(0x80000000) : UINT32_C(0x00800000); /* toward +inf */
      case 3:  return negative ? UINT32_C(0x80800000) : 0;                    /* toward -inf */
      default: return negative ? UINT32_C(0x80000000) : 0;                    /* nearest, zero */
   }
}

static uint64_t flush_d(int negative)
{
   switch (FCR31 & FCSR_RM_MASK)
   {
      case 2:  return negative ? UINT64_C(0x8000000000000000) : UINT64_C(0x0010000000000000);
      case 3:  return negative ? UINT64_C(0x8010000000000000) : 0;
      default: return negative ? UINT64_C(0x8000000000000000) : 0;
   }
}

/* ---- Host operations ------------------------------------------------- */

enum host_op { HOST_ADD, HOST_SUB, HOST_MUL, HOST_DIV, HOST_SQRT };

/* MXCSR exception flags to the I, U, O, Z, V order. */
static unsigned conditions_of(unsigned mxcsr)
{
   return ((mxcsr & 0x01) ? EXC_V : 0) | ((mxcsr & 0x04) ? EXC_Z : 0) | ((mxcsr & 0x08) ? EXC_O : 0)
        | ((mxcsr & 0x10) ? EXC_U : 0) | ((mxcsr & 0x20) ? EXC_I : 0);
}

/* MIPS rounding mode (0 nearest, 1 zero, 2 +inf, 3 -inf) to an MXCSR with
 * every exception masked, flags clear, FTZ and DAZ off. */
static unsigned guest_mxcsr(unsigned mips_rm)
{
   static const unsigned rc[4] = { 0, 3, 2, 1 };
   return 0x1F80u | (rc[mips_rm & 3] << 13);
}

#if defined(__x86_64__) || (defined(__i386__) && defined(__SSE2__))

#define SSE_RUN(insn, out_constraint, out, in_constraint, in) \
   __asm__ volatile("stmxcsr %[host]\n\tldmxcsr %[guest]\n\t" insn " %[src], %[dst]\n\t" \
                    "stmxcsr %[after]\n\tldmxcsr %[host]" \
                    : [dst] out_constraint (out), [host] "=m" (host), [after] "=m" (after) \
                    : [guest] "m" (guest), [src] in_constraint (in))

static unsigned host_arith_s(enum host_op op, unsigned rm, uint32_t a, uint32_t b, uint32_t *r)
{
   unsigned guest = guest_mxcsr(rm), host, after = 0;
   float x, y;
   memcpy(&x, &a, 4);
   memcpy(&y, &b, 4);
   switch (op)
   {
      case HOST_ADD:  SSE_RUN("addss", "+x", x, "x", y); break;
      case HOST_SUB:  SSE_RUN("subss", "+x", x, "x", y); break;
      case HOST_MUL:  SSE_RUN("mulss", "+x", x, "x", y); break;
      case HOST_DIV:  SSE_RUN("divss", "+x", x, "x", y); break;
      case HOST_SQRT: y = x; SSE_RUN("sqrtss", "=x", x, "x", y); break;
   }
   memcpy(r, &x, 4);
   return after;
}

static unsigned host_arith_d(enum host_op op, unsigned rm, uint64_t a, uint64_t b, uint64_t *r)
{
   unsigned guest = guest_mxcsr(rm), host, after = 0;
   double x, y;
   memcpy(&x, &a, 8);
   memcpy(&y, &b, 8);
   switch (op)
   {
      case HOST_ADD:  SSE_RUN("addsd", "+x", x, "x", y); break;
      case HOST_SUB:  SSE_RUN("subsd", "+x", x, "x", y); break;
      case HOST_MUL:  SSE_RUN("mulsd", "+x", x, "x", y); break;
      case HOST_DIV:  SSE_RUN("divsd", "+x", x, "x", y); break;
      case HOST_SQRT: y = x; SSE_RUN("sqrtsd", "=x", x, "x", y); break;
   }
   memcpy(r, &x, 8);
   return after;
}

static unsigned host_d_to_s(unsigned rm, uint64_t a, uint32_t *r)
{
   unsigned guest = guest_mxcsr(rm), host, after = 0;
   double y;
   float x = 0;
   memcpy(&y, &a, 8);
   SSE_RUN("cvtsd2ss", "+x", x, "x", y);
   memcpy(r, &x, 4);
   return after;
}

static unsigned host_s_to_d(unsigned rm, uint32_t a, uint64_t *r)
{
   unsigned guest = guest_mxcsr(rm), host, after = 0;
   float y;
   double x = 0;
   memcpy(&y, &a, 4);
   SSE_RUN("cvtss2sd", "+x", x, "x", y);
   memcpy(r, &x, 8);
   return after;
}

static unsigned host_int_to_s(unsigned rm, int64_t v, uint32_t *r)
{
   unsigned guest = guest_mxcsr(rm), host, after = 0;
   float x = 0;
   SSE_RUN("cvtsi2ssq", "+x", x, "r", v);
   memcpy(r, &x, 4);
   return after;
}

static unsigned host_int_to_d(unsigned rm, int64_t v, uint64_t *r)
{
   unsigned guest = guest_mxcsr(rm), host, after = 0;
   double x = 0;
   SSE_RUN("cvtsi2sdq", "+x", x, "r", v);
   memcpy(r, &x, 8);
   return after;
}

/* Rounds with `rm` and converts; MXCSR reports inexact and, for a value out
 * of the integer's range, invalid. */
static unsigned host_s_to_int(unsigned rm, int is_long, uint32_t a, int64_t *r)
{
   unsigned guest = guest_mxcsr(rm), host, after = 0;
   float y;
   memcpy(&y, &a, 4);
   if (is_long)
   {
      int64_t v;
      SSE_RUN("cvtss2si", "=r", v, "x", y);
      *r = v;
   }
   else
   {
      int32_t v;
      SSE_RUN("cvtss2si", "=r", v, "x", y);
      *r = v;
   }
   return after;
}

static unsigned host_d_to_int(unsigned rm, int is_long, uint64_t a, int64_t *r)
{
   unsigned guest = guest_mxcsr(rm), host, after = 0;
   double y;
   memcpy(&y, &a, 8);
   if (is_long)
   {
      int64_t v;
      SSE_RUN("cvtsd2si", "=r", v, "x", y);
      *r = v;
   }
   else
   {
      int32_t v;
      SSE_RUN("cvtsd2si", "=r", v, "x", y);
      *r = v;
   }
   return after;
}

#elif defined(__aarch64__)

/* The same operations on AArch64: FPCR set for the one instruction (the
 * rounding mode in RMode, bits 23:22: nearest 0, +inf 1, -inf 2, zero 3;
 * flush-to-zero, default NaN and every trap off), FPSR's cumulative flags
 * cleared before and read after, both restored. The flags are returned in
 * MXCSR's layout for conditions_of. As on x86, only zero, normal and
 * infinite operands get here. */
static uint64_t guest_fpcr(unsigned mips_rm)
{
   static const uint64_t rmode[4] = { 0, 3, 1, 2 };
   return rmode[mips_rm & 3] << 22;
}

/* FPSR IOC, DZC, OFC, UFC, IXC (bits 0-4) to MXCSR IE, ZE, OE, UE, PE. */
static unsigned mxcsr_of(uint64_t fpsr)
{
   return ((fpsr & 0x01) ? 0x01u : 0) | ((fpsr & 0x02) ? 0x04u : 0) | ((fpsr & 0x04) ? 0x08u : 0)
        | ((fpsr & 0x08) ? 0x10u : 0) | ((fpsr & 0x10) ? 0x20u : 0);
}

#define A64_RUN(insn, out_constraint, out, in_constraint, in) \
   __asm__ volatile("mrs %[host], fpcr\n\tmsr fpcr, %[guest]\n\tmrs %[host_sr], fpsr\n\tmsr fpsr, xzr\n\t" \
                    insn "\n\tmrs %[after], fpsr\n\tmsr fpsr, %[host_sr]\n\tmsr fpcr, %[host]" \
                    : [dst] out_constraint (out), [host] "=&r" (host), [host_sr] "=&r" (host_sr), \
                      [after] "=&r" (after) \
                    : [guest] "r" (guest), [src] in_constraint (in))

/* AArch64 reports underflow for every inexact value below the smallest normal,
 * even one that rounds up to it. The VR4300 reports it only when the value is
 * still below the smallest normal after rounding with an unbounded exponent.
 * So when the result is the smallest normal, the operation is repeated with an
 * operand scaled up by a power of two, away from the subnormals, and its result
 * compared with the smallest normal scaled the same. Only products and CVT.S.D
 * need this: a sum in this range is exact, and a quotient below a power of two
 * is never above the last representable number below it. */
#define FPSR_UFC UINT64_C(0x08)
#define MIN_NORMAL_S UINT32_C(0x00800000)
#define MIN_NORMAL_D UINT64_C(0x0010000000000000)
#define SCALE_S (UINT32_C(64) << 23)
#define SCALE_D (UINT64_C(512) << 52)

static unsigned host_arith_s(enum host_op op, unsigned rm, uint32_t a, uint32_t b, uint32_t *r)
{
   const uint64_t guest = guest_fpcr(rm);
   uint64_t host, host_sr, after = 0;
   float x, y;
   memcpy(&x, &a, 4);
   memcpy(&y, &b, 4);
   switch (op)
   {
      case HOST_ADD:  A64_RUN("fadd %s[dst], %s[dst], %s[src]", "+w", x, "w", y); break;
      case HOST_SUB:  A64_RUN("fsub %s[dst], %s[dst], %s[src]", "+w", x, "w", y); break;
      case HOST_MUL:  A64_RUN("fmul %s[dst], %s[dst], %s[src]", "+w", x, "w", y); break;
      case HOST_DIV:  A64_RUN("fdiv %s[dst], %s[dst], %s[src]", "+w", x, "w", y); break;
      case HOST_SQRT: y = x; A64_RUN("fsqrt %s[dst], %s[src]", "=w", x, "w", y); break;
   }
   memcpy(r, &x, 4);
   if (op == HOST_MUL && (after & FPSR_UFC) && (*r & 0x7FFFFFFF) == MIN_NORMAL_S)
   {
      /* The smaller factor is far below 1, so scaling it cannot overflow. */
      const int a_smaller = (a & 0x7FFFFFFF) < (b & 0x7FFFFFFF);
      uint32_t scaled;
      host_arith_s(op, rm, a_smaller ? a + SCALE_S : a, a_smaller ? b : b + SCALE_S, &scaled);
      if ((scaled & 0x7FFFFFFF) >= MIN_NORMAL_S + SCALE_S)
         after &= ~FPSR_UFC;
   }
   return mxcsr_of(after);
}

static unsigned host_arith_d(enum host_op op, unsigned rm, uint64_t a, uint64_t b, uint64_t *r)
{
   const uint64_t guest = guest_fpcr(rm);
   uint64_t host, host_sr, after = 0;
   double x, y;
   memcpy(&x, &a, 8);
   memcpy(&y, &b, 8);
   switch (op)
   {
      case HOST_ADD:  A64_RUN("fadd %d[dst], %d[dst], %d[src]", "+w", x, "w", y); break;
      case HOST_SUB:  A64_RUN("fsub %d[dst], %d[dst], %d[src]", "+w", x, "w", y); break;
      case HOST_MUL:  A64_RUN("fmul %d[dst], %d[dst], %d[src]", "+w", x, "w", y); break;
      case HOST_DIV:  A64_RUN("fdiv %d[dst], %d[dst], %d[src]", "+w", x, "w", y); break;
      case HOST_SQRT: y = x; A64_RUN("fsqrt %d[dst], %d[src]", "=w", x, "w", y); break;
   }
   memcpy(r, &x, 8);
   if (op == HOST_MUL && (after & FPSR_UFC) && (*r & INT64_MAX) == MIN_NORMAL_D)
   {
      const int a_smaller = (a & INT64_MAX) < (b & INT64_MAX);
      uint64_t scaled;
      host_arith_d(op, rm, a_smaller ? a + SCALE_D : a, a_smaller ? b : b + SCALE_D, &scaled);
      if ((scaled & INT64_MAX) >= MIN_NORMAL_D + SCALE_D)
         after &= ~FPSR_UFC;
   }
   return mxcsr_of(after);
}

static unsigned host_d_to_s(unsigned rm, uint64_t a, uint32_t *r)
{
   const uint64_t guest = guest_fpcr(rm);
   uint64_t host, host_sr, after = 0;
   double y;
   float x = 0;
   memcpy(&y, &a, 8);
   A64_RUN("fcvt %s[dst], %d[src]", "=w", x, "w", y);
   memcpy(r, &x, 4);
   if ((after & FPSR_UFC) && (*r & 0x7FFFFFFF) == MIN_NORMAL_S)
   {
      uint32_t scaled;
      host_d_to_s(rm, a + (UINT64_C(64) << 52), &scaled);
      if ((scaled & 0x7FFFFFFF) >= MIN_NORMAL_S + SCALE_S)
         after &= ~FPSR_UFC;
   }
   return mxcsr_of(after);
}

static unsigned host_s_to_d(unsigned rm, uint32_t a, uint64_t *r)
{
   const uint64_t guest = guest_fpcr(rm);
   uint64_t host, host_sr, after = 0;
   float y;
   double x = 0;
   memcpy(&y, &a, 4);
   A64_RUN("fcvt %d[dst], %s[src]", "=w", x, "w", y);
   memcpy(r, &x, 8);
   return mxcsr_of(after);
}

static unsigned host_int_to_s(unsigned rm, int64_t v, uint32_t *r)
{
   const uint64_t guest = guest_fpcr(rm);
   uint64_t host, host_sr, after = 0;
   float x = 0;
   A64_RUN("scvtf %s[dst], %x[src]", "=w", x, "r", v);
   memcpy(r, &x, 4);
   return mxcsr_of(after);
}

static unsigned host_int_to_d(unsigned rm, int64_t v, uint64_t *r)
{
   const uint64_t guest = guest_fpcr(rm);
   uint64_t host, host_sr, after = 0;
   double x = 0;
   A64_RUN("scvtf %d[dst], %x[src]", "=w", x, "r", v);
   memcpy(r, &x, 8);
   return mxcsr_of(after);
}

/* Rounds with `rm` (FRINTX, which reports inexact) and converts the integral
 * value (FCVTZS, which reports invalid when it is out of the integer's
 * range), as cvtss2si does in one instruction. */
static unsigned host_s_to_int(unsigned rm, int is_long, uint32_t a, int64_t *r)
{
   const uint64_t guest = guest_fpcr(rm);
   uint64_t host, host_sr, after = 0;
   float y;
   memcpy(&y, &a, 4);
   if (is_long)
   {
      int64_t v;
      A64_RUN("frintx %s[src], %s[src]\n\tfcvtzs %x[dst], %s[src]", "=r", v, "w", y);
      *r = v;
   }
   else
   {
      int32_t v;
      A64_RUN("frintx %s[src], %s[src]\n\tfcvtzs %w[dst], %s[src]", "=r", v, "w", y);
      *r = v;
   }
   return mxcsr_of(after);
}

static unsigned host_d_to_int(unsigned rm, int is_long, uint64_t a, int64_t *r)
{
   const uint64_t guest = guest_fpcr(rm);
   uint64_t host, host_sr, after = 0;
   double y;
   memcpy(&y, &a, 8);
   if (is_long)
   {
      int64_t v;
      A64_RUN("frintx %d[src], %d[src]\n\tfcvtzs %x[dst], %d[src]", "=r", v, "w", y);
      *r = v;
   }
   else
   {
      int32_t v;
      A64_RUN("frintx %d[src], %d[src]\n\tfcvtzs %w[dst], %d[src]", "=r", v, "w", y);
      *r = v;
   }
   return mxcsr_of(after);
}

#else
#error "fpu_ops.c needs an SSE or AArch64 host; a portable version (fenv, built without -ffast-math) is not written yet"
#endif

/* ---- Shared tails ---------------------------------------------------- */

/* checkFPUExceptions + fpuCheckOutput for a single-precision result. `cvt`:
 * a conversion, whose host invalid is an unimplemented operation
 * (CHECK_FPE_CONV). */
static int finish_s(unsigned mxcsr, uint32_t r, uint32_t *out)
{
   const unsigned c = conditions_of(mxcsr);
   if ((c & EXC_U) && underflow_traps())
      return unimplemented();
   if (c && raise(c))
      return 0;
   switch (class_s(r))
   {
      case CLASS_SUBNORMAL:
         if (underflow_traps())
            return unimplemented();
         raise(EXC_U | EXC_I);
         r = flush_s(r >> 31);
         break;
      case CLASS_QNAN:
      case CLASS_SNAN:
         r = CANONICAL_NAN_S;
         break;
      default:
         break;
   }
   *out = r;
   return 1;
}

static int finish_d(unsigned mxcsr, uint64_t r, uint64_t *out)
{
   const unsigned c = conditions_of(mxcsr);
   if ((c & EXC_U) && underflow_traps())
      return unimplemented();
   if (c && raise(c))
      return 0;
   switch (class_d(r))
   {
      case CLASS_SUBNORMAL:
         if (underflow_traps())
            return unimplemented();
         raise(EXC_U | EXC_I);
         r = flush_d((int)(r >> 63));
         break;
      case CLASS_QNAN:
      case CLASS_SNAN:
         r = CANONICAL_NAN_D;
         break;
      default:
         break;
   }
   *out = r;
   return 1;
}

/* fpuCheckInputs (two operands): a quiet NaN or a subnormal is unimplemented;
 * a signaling NaN is an invalid operation whose result is the canonical NaN.
 * Returns -1 to go on with the operation, else the operation's return. */
static int check_inputs(enum fpu_class a, enum fpu_class b)
{
   if (a == CLASS_QNAN || b == CLASS_QNAN)
      return unimplemented();
   if (a == CLASS_SUBNORMAL || b == CLASS_SUBNORMAL)
      return unimplemented();
   if (a == CLASS_SNAN || b == CLASS_SNAN)
      return raise(EXC_V) ? 0 : 1;
   return -1;
}

/* fpuCheckInput (one operand). */
static int check_input(enum fpu_class a)
{
   if (a == CLASS_SUBNORMAL || a == CLASS_QNAN)
      return unimplemented();
   if (a == CLASS_SNAN)
      return raise(EXC_V) ? 0 : 1;
   return -1;
}

static enum host_op host_op_of(enum fpu_arith op)
{
   switch (op)
   {
      case FPU_ADD: return HOST_ADD;
      case FPU_SUB: return HOST_SUB;
      case FPU_MUL: return HOST_MUL;
      case FPU_DIV: return HOST_DIV;
      default:      return HOST_SQRT;
   }
}

/* ---- Operations -------------------------------------------------------- */

#if defined(__aarch64__)
#define FPU_OPAQUE(v) __asm__("" : "+w"(v))
static int host_rounds_to_nearest(void)
{
   uint64_t fpcr;
   __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
   return !(fpcr & (UINT64_C(3) << 22));
}
#else
#define FPU_OPAQUE(v) __asm__("" : "+x"(v))
static int host_rounds_to_nearest(void)
{
   unsigned mxcsr;
   __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
   return !(mxcsr & 0x6000);
}
#endif

/* Whether the bits are those of a normal number or a zero. */
static int ordinary_s(uint32_t v)
{
   const uint32_t e = (v >> 23) & 0xFF;
   return e ? e != 0xFF : !(v << 1);
}

/* FADD_S, FSUB_S, FMUL_S and FDIV_S of normal numbers and zeros to a normal
 * number or a zero, rounded to nearest: the only condition left is inexact.
 * Returns -1, with nothing changed, for anything else, and otherwise as
 * fpu_arith_s does.
 *
 * The operation is done in double precision and its result rounded to
 * single. That gives the correctly rounded single, because a double has more
 * than twice a single's 24 bits and two (Figueroa, "When is double rounding
 * innocuous?", 1995). Inexact is then found without flags:
 *   product:  a double holds it exactly, so compare the two results;
 *   quotient: it is exact when result * divisor, which a double holds
 *             exactly, is the dividend;
 *   sum r = x + y: it is exact when r - x = y and r - y = x. The difference
 *             with the larger operand has no rounding error, so if r is off,
 *             that one shows it.
 * A result whose exponent is the smallest goes the other way: whether it
 * counts as tiny before it is rounded is the host's choice. */
static int ordinary_arith_s(enum fpu_arith op, uint32_t fs, uint32_t ft, uint32_t *result)
{
   float a, b, r;
   double x, y, wide, back;
   uint32_t bits;
   int inexact;

   if ((FCR31 & FCSR_RM_MASK) || !ordinary_s(fs) || !ordinary_s(ft) || !host_rounds_to_nearest())
      return -1;
   if (op == FPU_SUB)
      ft ^= UINT32_C(0x80000000);
   memcpy(&a, &fs, 4);
   memcpy(&b, &ft, 4);
   x = a;
   y = b;
   FPU_OPAQUE(x);
   FPU_OPAQUE(y);
   switch (op)
   {
      case FPU_ADD:
      case FPU_SUB: wide = x + y; break;
      case FPU_MUL: wide = x * y; break;
      case FPU_DIV:
         if (!(ft << 1))
            return -1;
         wide = x / y;
         break;
      default: return -1;
   }
   FPU_OPAQUE(wide);
   r = (float)wide;
   FPU_OPAQUE(r);
   memcpy(&bits, &r, 4);
   if ((bits >> 23 & 0xFF) - 2 > 0xFE - 2)
   {
      uint64_t wide_bits;
      memcpy(&wide_bits, &wide, 8);
      if (wide_bits << 1)
         return -1;
   }
   back = r;
   FPU_OPAQUE(back);
   if (op == FPU_MUL)
      inexact = back != wide;
   else if (op == FPU_DIV)
   {
      double product = back * y;
      FPU_OPAQUE(product);
      inexact = product != x;
   }
   else
   {
      double without_x = back - x, without_y = back - y;
      FPU_OPAQUE(without_x);
      FPU_OPAQUE(without_y);
      inexact = without_x != y || without_y != x;
   }
   start();
   if (inexact && raise(EXC_I))
      return 0;
   *result = bits;
   return 1;
}

/* FADD_S, FSUB_S, FMUL_S, FDIV_S, FSQRT_S, FABS_S, FNEG_S. */
int fpu_arith_s(enum fpu_arith op, uint32_t fs, uint32_t ft, uint32_t *result)
{
   int checked;
   if (op <= FPU_DIV && (checked = ordinary_arith_s(op, fs, ft, result)) >= 0)
      return checked;
   start();
   if (op <= FPU_DIV)
      checked = check_inputs(class_s(fs), class_s(ft));
   else
      checked = check_input(class_s(fs));
   if (checked == 1)
      *result = CANONICAL_NAN_S;
   if (checked >= 0)
      return checked;
   if (op == FPU_ABS)
      return finish_s(0, fs & UINT32_C(0x7FFFFFFF), result);
   if (op == FPU_NEG)
      return finish_s(0, fs ^ UINT32_C(0x80000000), result);
   {
      uint32_t r;
      const unsigned mxcsr = host_arith_s(host_op_of(op), FCR31 & FCSR_RM_MASK, fs, ft, &r);
      return finish_s(mxcsr, r, result);
   }
}

int fpu_arith_d(enum fpu_arith op, uint64_t fs, uint64_t ft, uint64_t *result)
{
   int checked;
   start();
   if (op <= FPU_DIV)
      checked = check_inputs(class_d(fs), class_d(ft));
   else
      checked = check_input(class_d(fs));
   if (checked == 1)
      *result = CANONICAL_NAN_D;
   if (checked >= 0)
      return checked;
   if (op == FPU_ABS)
      return finish_d(0, fs & UINT64_C(0x7FFFFFFFFFFFFFFF), result);
   if (op == FPU_NEG)
      return finish_d(0, fs ^ UINT64_C(0x8000000000000000), result);
   {
      uint64_t r;
      const unsigned mxcsr = host_arith_d(host_op_of(op), FCR31 & FCSR_RM_MASK, fs, ft, &r);
      return finish_d(mxcsr, r, result);
   }
}

/* FCVT_S_D: the input is checked like an arithmetic operand. */
int fpu_cvt_s_d(uint64_t fs, uint32_t *result)
{
   int checked;
   uint32_t r;
   start();
   checked = check_input(class_d(fs));
   if (checked == 1)
      *result = CANONICAL_NAN_S;
   if (checked >= 0)
      return checked;
   const unsigned mxcsr = host_d_to_s(FCR31 & FCSR_RM_MASK, fs, &r);
   return finish_s(mxcsr, r, result);
}

/* FCVT_D_S: exact for every accepted input. */
int fpu_cvt_d_s(uint32_t fs, uint64_t *result)
{
   int checked;
   uint64_t r;
   start();
   checked = check_input(class_s(fs));
   if (checked == 1)
      *result = CANONICAL_NAN_D;
   if (checked >= 0)
      return checked;
   const unsigned mxcsr = host_s_to_d(FCR31 & FCSR_RM_MASK, fs, &r);
   return finish_d(mxcsr, r, result);
}

/* FCVT_S_L/FCVT_D_L accept only integers in [-2^55, 2^55); outside that the
 * conversion is unimplemented (ares FCVT_S_L: 0x0080000000000000). */
static int long_out_of_range(int64_t v)
{
   return v >= INT64_C(0x0080000000000000) || v < -INT64_C(0x0080000000000000);
}

/* FCVT_S_W, FCVT_S_L. */
int fpu_cvt_s_int(int64_t fs, int is_long, uint32_t *result)
{
   uint32_t r;
   start();
   if (!is_long)
      fs = (int32_t)fs;
   else if (long_out_of_range(fs))
      return unimplemented();
   const unsigned mxcsr = host_int_to_s(FCR31 & FCSR_RM_MASK, fs, &r);
   return finish_s(mxcsr, r, result);
}

/* FCVT_D_W, FCVT_D_L. */
int fpu_cvt_d_int(int64_t fs, int is_long, uint64_t *result)
{
   uint64_t r;
   start();
   if (!is_long)
      fs = (int32_t)fs;
   else if (long_out_of_range(fs))
      return unimplemented();
   const unsigned mxcsr = host_int_to_d(FCR31 & FCSR_RM_MASK, fs, &r);
   return finish_d(mxcsr, r, result);
}

static unsigned mips_rm_of(enum fpu_round mode)
{
   switch (mode)
   {
      case FPU_ROUND_NEAREST: return 0;
      case FPU_ROUND_ZERO:    return 1;
      case FPU_ROUND_UP:      return 2;
      case FPU_ROUND_DOWN:    return 3;
      default:                return FCR31 & FCSR_RM_MASK;
   }
}

/* The tail of a conversion to an integer: a host invalid (the rounded value
 * is out of the integer's range) is unimplemented (CHECK_FPE_CONV); inexact
 * is the only other condition. */
static int finish_int(unsigned mxcsr, int64_t v, int64_t *result)
{
   const unsigned c = conditions_of(mxcsr);
   if (c & EXC_V)
      return unimplemented();
   if (c && raise(c))
      return 0;
   *result = v;
   return 1;
}

/* fpuCheckInputConv: subnormals, infinities and NaNs are unimplemented, and
 * so are values outside (-2^53, 2^53) for L (ares fpuCheckInputConv<s64>). For
 * W the rounded value decides (finish_int): -2147483648.5 rounds into the
 * range in three of the four modes (Accu64 1828, on a console). */
int fpu_to_int_s(uint32_t fs, enum fpu_round mode, int is_long, int64_t *result)
{
   const enum fpu_class c = class_s(fs);
   const unsigned magnitude_exponent = (fs >> 23) & 0xFF;     /* biased */
   int64_t v;
   start();
   if (c == CLASS_SUBNORMAL || c == CLASS_INF || is_nan(c))
      return unimplemented();
   if (is_long && magnitude_exponent >= 127 + 53)
      return unimplemented();
   const unsigned mxcsr = host_s_to_int(mips_rm_of(mode), is_long, fs, &v);
   return finish_int(mxcsr, v, result);
}

int fpu_to_int_d(uint64_t fs, enum fpu_round mode, int is_long, int64_t *result)
{
   const enum fpu_class c = class_d(fs);
   const unsigned magnitude_exponent = (unsigned)((fs >> 52) & 0x7FF);
   int64_t v;
   start();
   if (c == CLASS_SUBNORMAL || c == CLASS_INF || is_nan(c))
      return unimplemented();
   if (is_long && magnitude_exponent >= 1023 + 53)
      return unimplemented();
   const unsigned mxcsr = host_d_to_int(mips_rm_of(mode), is_long, fs, &v);
   return finish_int(mxcsr, v, result);
}
