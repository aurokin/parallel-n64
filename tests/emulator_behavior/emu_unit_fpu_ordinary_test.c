/* COP1's short way for ordinary single-precision operands
 * (ordinary_arith_s in r4300/fpu_ops.c) decides result and inexact by
 * arithmetic; the long way reads the host's flags. For every operand pair the
 * short way takes, both must give the same result, FCSR and exception. */
#include <stdio.h>

#include "r4300/fpu_ops.c"

uint32_t FCR0, FCR31;

static uint64_t state = UINT64_C(0x9E3779B97F4A7C15);
static uint64_t next(void)
{
   state ^= state << 13;
   state ^= state >> 7;
   state ^= state << 17;
   return state * UINT64_C(0x2545F4914F6CDD1D) >> 16;
}

/* The long way, as fpu_arith_s takes it. */
static int by_flags(enum fpu_arith op, uint32_t fs, uint32_t ft, uint32_t *result)
{
   uint32_t r;
   unsigned mxcsr;
   int checked;
   start();
   checked = check_inputs(class_s(fs), class_s(ft));
   if (checked == 1)
      *result = CANONICAL_NAN_S;
   if (checked >= 0)
      return checked;
   mxcsr = host_arith_s(host_op_of(op), FCR31 & FCSR_RM_MASK, fs, ft, &r);
   return finish_s(mxcsr, r, result);
}

static unsigned long taken[4], inexact[4];
static int failures;

static void compare(enum fpu_arith op, uint32_t fs, uint32_t ft, uint32_t fcsr)
{
   uint32_t quick = 0xDEADBEEF, slow = 0xDEADBEEF, quick_fcsr, slow_fcsr;
   int a, b;
   FCR31 = fcsr;
   a = ordinary_arith_s(op, fs, ft, &quick);
   quick_fcsr = FCR31;
   if (a < 0)
   {
      if (quick_fcsr == fcsr && quick == 0xDEADBEEF)
         return;
      printf("FAIL op %d %08x %08x FCSR %08x: declined, but changed something\n", (int)op, fs, ft, fcsr);
      ++failures;
      return;
   }
   ++taken[op];
   FCR31 = fcsr;
   b = by_flags(op, fs, ft, &slow);
   slow_fcsr = FCR31;
   inexact[op] += (slow_fcsr >> FCSR_CAUSE_SHIFT) & 1;
   if ((a != b || quick != slow || quick_fcsr != slow_fcsr) && ++failures <= 20)
      printf("FAIL op %d %08x %08x FCSR %08x: %d %08x %08x, by the flags %d %08x %08x\n", (int)op, fs, ft, fcsr,
             a, quick, quick_fcsr, b, slow, slow_fcsr);
}

/* Operand kinds: any bits; exponents close together, with short mantissas as
 * often as full ones, so that exact results are common; the edges. */
static uint32_t operand(uint32_t near)
{
   static const uint32_t edges[] = { 0, 0x80000000, 0x00800000, 0x00800001, 0x00FFFFFF, 0x01000000, 0x7F7FFFFF, 0xFF7FFFFF,
      0x3F800000, 0x3F800001, 0x3F7FFFFF, 0x4B800000, 0x4B7FFFFF, 0x34000000, 0x33800000, 0x33FFFFFF, 0x7F800000, 0x7FC00000, 1 };
   const uint64_t v = next();
   uint32_t mantissa = (uint32_t)v & 0x7FFFFF, e;
   switch (v >> 40 & 7)
   {
      case 0: return (uint32_t)(v >> 3);
      case 1: return edges[(v >> 8) % (sizeof(edges) / sizeof(edges[0]))];
      case 2:
      case 3: mantissa &= 0x7FFFFFu << (v >> 24 & 31) % 24; break;
      default: break;
   }
   e = ((near >> 23 & 0xFF) + (uint32_t)(v >> 32 & 63) - 31) & 0xFF;
   return (uint32_t)(v >> 47 & 1) << 31 | e << 23 | (mantissa & 0x7FFFFF);
}

int main(void)
{
   static const uint32_t fcsr[] = { 0, FCSR_FS, EXC_I << FCSR_ENABLE_SHIFT, 0x3F07C, 0x01000F80, 1, 2, 3 };
   unsigned long i;
   unsigned op;
   for (i = 0; i < 6000000; ++i)
   {
      const uint32_t fs = operand((uint32_t)(next() & 0x7F800000)), ft = operand(fs);
      for (op = FPU_ADD; op <= FPU_DIV; ++op)
         compare((enum fpu_arith)op, fs, ft, fcsr[next() & 7]);
   }
   /* The pairs mean something only if both answers came up often. */
   for (op = FPU_ADD; op <= FPU_DIV; ++op)
   {
      const int enough = taken[op] > 1000000 && inexact[op] > taken[op] / 20 && inexact[op] < taken[op] / 20 * 19;
      printf("%s op %u: %lu pairs, %lu inexact\n", enough ? "ok  " : "FAIL", op, taken[op], inexact[op]);
      failures += !enough;
   }
   return failures ? 1 : 0;
}
