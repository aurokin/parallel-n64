/* The block JIT's inline arithmetic and conversions must give
 * exactly what the shared implementation gives (fpu_ops.c, used as is by the
 * pure interpreter): the same fd, FCSR and exception for every operand class
 * and FCSR setting. Random operands: normal values over the whole exponent
 * range (including ones that overflow, underflow or cancel), zeros,
 * infinities, subnormals and both NaN kinds, under every rounding mode, with
 * FS on or off and random enables. Each run stores FCSR and fd after every
 * operation, and the handler stores FCSR when an exception is taken; the
 * engines' stores must match. The rules themselves are checked by
 * emu.unit.cpu_fpu_arith. */
#include <stdio.h>
#include <string.h>
#ifdef __SSE2__
#include <xmmintrin.h>
#endif

#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define DATA 0x00200000u
#define OUT 0x00300000u
#define OPS 208
#define BINARY_RUNS 12
#define EDGE_OPS 16
#define SINGLE_CASES (BINARY_RUNS + EDGE_OPS * 2)
/* Each of ADD.S, SUB.S and MUL.S with each host rounding mode. */
#define RUNS (SINGLE_CASES + 12)

static uint64_t state = UINT64_C(0x9E3779B97F4A7C15);
static uint64_t next(void)
{
   state ^= state << 13;
   state ^= state >> 7;
   state ^= state << 17;
   return state;
}

static uint64_t operand(int dbl)
{
   const unsigned kind = (unsigned)(next() % 20);
   const uint64_t sign = (next() & 1) ? (dbl ? UINT64_C(0x8000000000000000) : 0x80000000u) : 0;
   const uint64_t r = next();
   if (dbl) {
      const uint64_t m = r & UINT64_C(0xFFFFFFFFFFFFF);
      switch (kind) {
      case 0: return sign;                                          /* zero */
      case 1: return sign | UINT64_C(0x7FF0000000000000);           /* infinity */
      case 2: return sign | (m ? m : 1);                            /* subnormal */
      case 3: return UINT64_C(0x7FF0000000000000) | (m & UINT64_C(0x7FFFFFFFFFFFF)) | 1;  /* VR4300 quiet NaN */
      case 4: return UINT64_C(0x7FF8000000000000) | m;              /* VR4300 signaling NaN */
      case 5: return sign | (UINT64_C(0x7FE) << 52) | m;             /* near overflow */
      case 6: return sign | (UINT64_C(0x001) << 52) | m;             /* near underflow */
      case 7: return sign | UINT64_C(0x3FF0000000000000);           /* exactly 1 */
      default: return sign | ((UINT64_C(0x3FF) - 40 + (r >> 58)) << 52) | m;   /* ordinary */
      }
   } else {
      const uint32_t m = (uint32_t)r & 0x7FFFFF;
      switch (kind) {
      case 0: return sign;
      case 1: return sign | 0x7F800000u;
      case 2: return sign | (m ? m : 1);
      case 3: return 0x7F800000u | (m & 0x3FFFFF) | 1;
      case 4: return 0x7FC00000u | m;
      case 5: return sign | (0xFEu << 23) | m;
      case 6: return sign | (0x01u << 23) | m;
      case 7: return sign | 0x3F800000u;
      default: return sign | ((127u - 12 + (uint32_t)(r >> 60)) << 23) | m;
      }
   }
}

static uint32_t mips_ctc1(unsigned rt, unsigned rd) { return 0x44C00000u | (rt << 16) | (rd << 11); }
static uint32_t mips_cfc1(unsigned rt, unsigned rd) { return 0x44400000u | (rt << 16) | (rd << 11); }
static uint32_t mips_dmtc1(unsigned rt, unsigned fs) { return 0x44A00000u | (rt << 16) | (fs << 11); }
static uint32_t mips_dmfc1(unsigned rt, unsigned fs) { return 0x44200000u | (rt << 16) | (fs << 11); }

static uint32_t data[OPS * 4];
static uint32_t ops[OPS];
static uint32_t fcsrs[OPS];
static uint32_t results[3][RUNS][OPS * 6];

static void build(int run)
{
   size_t i;
   for (i = 0; i < OPS; ++i) {
      unsigned funct = (unsigned)(next() % 4), dbl = (unsigned)(next() & 1);
      unsigned fmt = dbl ? 17 : 16;
      uint64_t a = operand((int)dbl), b = operand((int)dbl);
      const unsigned enables = (next() % 10) < 6 ? 0 : (next() % 2) ? 0x800 : (unsigned)(next() & 0xF80);
      if (run >= SINGLE_CASES) {
         /* Half-ulp ties in both directions, carries, exact cancellation,
          * the 29-bit widening boundary and the normal-result boundaries. */
         static const uint32_t pairs[][2] = {
            {0x3f800000,0x33800000}, {0x3f800001,0x33800000},
            {0x3f800000,0x33800001}, {0x3f800000,0x337fffff},
            {0x3fffffff,0x33800000}, {0xbf800000,0x33000000},
            {0x3f800000,0xbf800000}, {0xbf800001,0x3f800000},
            {0x3f800001,0x3fc00000}, {0x3f800003,0x3fc00000},
            {0x7f7fffff,0x40000000}, {0x00800000,0x3f000000},
            {0x00800001,0x80800000}, {0x00800000,0x3f800000},
            {0x3f800000,0xb17fffff}, {0x3fffffff,0xb17fffff},
            {0x3fffffff,0x317fffff}, {0xb0ffffff,0x3f800000},
            {0x3f800000,0x30ffffff}, {0x80000000,0x80000000},
            {0x3f800000,0x80000000}, {0x00000001,0},
            {0x7f800000,0}, {0x7fc00000,0x3f800000},
            {0x7f800001,0x80000000},
            /* A product that is tiny until it is rounded to 24 bits at the
             * smallest exponent: the smallest normal number, with underflow. */
            {0x3f7fffff,0x00800000}
         };
         size_t index = (i / 8) % (sizeof(pairs)/sizeof(pairs[0]));
         fmt = 16;
         funct = (unsigned)(run - SINGLE_CASES) % 3;
         a = pairs[index][0];
         b = pairs[index][1];
      } else if (run >= BINARY_RUNS) {
         /* Two batches per op cover each input with four rounding modes
          * and enabled/disabled exceptions. The last two ops put zero
          * on opposite sides of MUL.S, including 0 * NaN and 0 * tiny. */
         static const struct { unsigned format, function; } edge_ops[EDGE_OPS] = {
            {16, 4}, {17, 4},       /* SQRT.S, SQRT.D */
            {16, 5}, {17, 5},       /* ABS.S, ABS.D */
            {16, 7}, {17, 7},       /* NEG.S, NEG.D */
            {16, 13}, {17, 13},     /* TRUNC.W.S, TRUNC.W.D */
            {16, 36}, {17, 36},     /* CVT.W.S, CVT.W.D */
            {17, 32}, {16, 33},     /* CVT.S.D, CVT.D.S */
            {20, 32}, {20, 33},     /* CVT.S.W, CVT.D.W */
            {16, 2}, {16, 2}        /* MUL.S with zero in ft, then fs */
         };
         static const int32_t words[] = {0,1,-1,16777215,-16777215,16777216,
            -16777216,16777217,-16777217,INT32_MAX,INT32_MIN};
         static const uint32_t singles[] = {0,0x80000000,1,0x80000001,0x007fffff,
            0x00800000,0x7f800000,0xff800000,0x7fc00001,0x7f800001,
            0x3f000000,0xbf000000,0x3fc00000,0xbfc00000,0x4effffff,
            0x4f000000,0xcf000000,0xcf000001,0x7f7fffff};
         static const uint64_t doubles[] = {0,UINT64_C(1)<<63,1,UINT64_C(0x8000000000000001),
            UINT64_C(0x000fffffffffffff),UINT64_C(0x0010000000000000),
            UINT64_C(0x7ff0000000000000),UINT64_C(0xfff0000000000000),
            UINT64_C(0x7ff8000000000001),UINT64_C(0x7ff0000000000001),
            UINT64_C(0x3fe0000000000000),UINT64_C(0xbfe0000000000000),
            UINT64_C(0x3ff8000000000000),UINT64_C(0xbff8000000000000),
            UINT64_C(0x41dfffffffffffff),UINT64_C(0x41e0000000000000),
            UINT64_C(0xc1e0000000000000),UINT64_C(0xc1e0000000000001),
            UINT64_C(0x7fefffffffffffff)};
         unsigned op = (unsigned)(run - BINARY_RUNS) % EDGE_OPS;
         size_t sample = (i + OPS * ((unsigned)(run - BINARY_RUNS) / EDGE_OPS)) / 8;
         fmt = edge_ops[op].format;
         funct = edge_ops[op].function;
         if (fmt == 20)
            a = (uint32_t)words[sample % (sizeof(words)/sizeof(words[0]))];
         else if (fmt == 17)
            a = doubles[sample % (sizeof(doubles)/sizeof(doubles[0]))];
         else
            a = singles[sample % (sizeof(singles)/sizeof(singles[0]))];
         if (funct == 2) {
            b = (sample & 1) ? 0x80000000u : 0;
            if (op == EDGE_OPS - 1) {
               uint64_t swap = a;
               a = b;
               b = swap;
            }
         }
      }
      ops[i] = (0x44000000u | (fmt << 21)) | (4u << 16) | (2u << 11) | (6u << 6) | funct;
      fcsrs[i] = (unsigned)(next() & 3) | ((next() & 1) ? 0x1000000u : 0) | enables;
      if (run >= BINARY_RUNS)
         fcsrs[i] = (unsigned)(i & 3) | ((i & 4) ? 0xf80u : 0) | ((run - BINARY_RUNS >= EDGE_OPS) ? 0x1000000u : 0);
      if (run >= SINGLE_CASES)
         fcsrs[i] = (unsigned)(i & 3) | ((i & 4) ? 0xf80u : 0) |
            (run >= SINGLE_CASES + 3 ? 0x1000000u : 0) | 0x40u;
      data[4 * i] = (uint32_t)(a >> 32);
      data[4 * i + 1] = (uint32_t)a;
      data[4 * i + 2] = (uint32_t)(b >> 32);
      data[4 * i + 3] = (uint32_t)b;
   }
}

#ifdef __SSE2__
static unsigned saved_host, requested_host, observed_host, host_hooks;
static void check_host_environment(void)
{
   if (host_hooks++ == 0) {
      saved_host = _mm_getcsr();
      _mm_setcsr(requested_host);
   } else {
      observed_host = _mm_getcsr();
      _mm_setcsr(saved_host);
   }
}
#endif

static int run(enum cpu_engine e, uint32_t *out, int batch)
{
   struct mips_program p, h;
   size_t i;
   p.count = h.count = 0;
   emit(&h, mips_cfc1(K0, 31));
   emit(&h, mips_sd(K0, 16, S4));
   emit(&h, mips_ctc1(R0, 31));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_addiu(K1, K1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
   cpu_harness_load(DATA, data, OPS * 4);
   emit_li(&p, T0, 0x34000000u);
   emit(&p, mips_mtc0(T0, 12));
   emit_li(&p, S5, 0x80000000u | DATA);
   emit_li(&p, S4, 0x80000000u | OUT);
#ifdef __SSE2__
   if (batch >= SINGLE_CASES && e == ENGINE_PURE) {
      requested_host = 0x1f80u | (((unsigned)batch & 3) << 13)
         | ((batch & 1) ? 0x8040u : 0) | ((batch & 2) ? 0x11u : 0);
      host_hooks = 0;
      cpu_harness_set_hook(check_host_environment);
      emit_li(&p, S3, CPU_HARNESS_HOOK);
      emit(&p, mips_sw(R0, 0, S3));
   }
#endif
   for (i = 0; i < OPS; ++i) {
      emit_li(&p, T0, fcsrs[i]);
      emit(&p, mips_ctc1(T0, 31));
      emit(&p, mips_ld(T1, 0, S5));
      emit(&p, mips_ld(T2, 8, S5));
      emit(&p, mips_dmtc1(T1, 2));
      emit(&p, mips_dmtc1(T2, 4));
      emit(&p, mips_dmtc1(T3, 6));
      emit(&p, mips_sd(R0, 16, S4));
      emit(&p, ops[i]);
      emit(&p, mips_cfc1(T9, 31));
      emit(&p, mips_sd(T9, 0, S4));
      emit(&p, mips_dmfc1(T8, 6));
      emit(&p, mips_sd(T8, 8, S4));
      emit(&p, mips_addiu(S5, S5, 16));
      emit(&p, mips_addiu(S4, S4, 24));
   }
#ifdef __SSE2__
   if (batch >= SINGLE_CASES && e == ENGINE_PURE)
      emit(&p, mips_sw(R0, 0, S3));
#endif
   emit_stop(&p);
   cpu_harness_set_gpr(T3, UINT64_C(0xDEADBEEFDEADBEEF));
   if (!cpu_harness_run(e, p.words, p.count, CODE))
      return 0;
#ifdef __SSE2__
   if (batch >= SINGLE_CASES && e == ENGINE_PURE) {
      cpu_harness_set_hook(NULL);
      /* The control bits come back: rounding, masks, DAZ and FTZ. The status
       * flags (the low six) belong to the caller under the x86-64 ABI, and
       * ordinary_arith_s in fpu_ops.c leaves them as its operations do. */
      if (host_hooks != 2 || (observed_host ^ requested_host) & ~0x3Fu) {
         printf("FAIL batch %d host MXCSR %08x, want %08x, hooks %u\n",
                batch, observed_host, requested_host, host_hooks);
         return 0;
      }
   }
#endif
   for (i = 0; i < OPS * 6; ++i)
      out[i] = cpu_harness_read_word(OUT + 4 * (uint32_t)i);
   return 1;
}

int main(void)
{
   int r, failures = 0;
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (r = 0; r < RUNS; ++r) {
      build(r);
      for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
         if (!run(e, results[e][r], r)) {
            printf("FAIL %-18s run %d did not stop\n", cpu_engine_names[e], r);
            return 1;
         }
      for (e = ENGINE_CACHED; e <= ENGINE_CACHED; ++e) {
         size_t i;
         for (i = 0; i < OPS; ++i)
            if (memcmp(&results[e][r][6 * i], &results[ENGINE_PURE][r][6 * i], 24)) {
               const uint32_t *x = &results[e][r][6 * i], *y = &results[ENGINE_PURE][r][6 * i];
               if (failures++ < 12)
                  printf("FAIL %-18s run %d op %u (0x%08x, FCSR 0x%08x, fs 0x%08x%08x, ft 0x%08x%08x): "
                         "FCSR %08x fd %08x%08x exc-FCSR %08x, pure %08x %08x%08x %08x\n",
                         cpu_engine_names[e], r, (unsigned)i, ops[i], fcsrs[i],
                         data[4 * i], data[4 * i + 1], data[4 * i + 2], data[4 * i + 3],
                         x[1], x[2], x[3], x[5], y[1], y[2], y[3], y[5]);
            }
      }
   }
   if (!failures)
      printf("ok   %d operations: engines match the shared implementation\n", RUNS * OPS);
   return failures ? 1 : 0;
}
