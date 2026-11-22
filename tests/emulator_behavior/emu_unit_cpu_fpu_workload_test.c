/* Counts how many COP1 operations of a game-like workload take the shared
 * implementation (fpu_ops.c) on the recompiler: a 4x4 single-precision matrix
 * times 64 vectors (MUL.S, ADD.S), normalising those vectors (MUL.S, ADD.S,
 * SQRT.S, DIV.S) and int-to-float conversions (CVT.S.W) with a float-to-int
 * conversion back (TRUNC.W.S), under libultra's FCSR (FS | EV,
 * papermario/src/os/initialize.c). With the inline path every ADD/SUB/MUL/
 * DIV takes the shared implementation only for an operand or result outside
 * the common case, which this data never produces; SQRT and the conversions
 * always call it. The test checks that count and that the results match the
 * pure interpreter's, and prints the numbers. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "r4300/fpu_ops.h"

#define CODE 0x00001000u
#define MATRIX 0x00200000u
#define VECTORS 0x00201000u
#define RESULT 0x00202000u
#define INTS 0x00203000u
#define COUNT 64

static uint32_t mips_ctc1(unsigned rt, unsigned rd) { return 0x44C00000u | (rt << 16) | (rd << 11); }
static uint32_t lwc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x31, base, ft, (uint16_t)off); }
static uint32_t swc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x39, base, ft, (uint16_t)off); }
static uint32_t fop(unsigned funct, unsigned fd, unsigned fs, unsigned ft) { return 0x46000000u | (ft << 16) | (fs << 11) | (fd << 6) | funct; }
static uint32_t cvt_s_w(unsigned fd, unsigned fs) { return 0x46800020u | (fs << 11) | (fd << 6); }
static uint32_t bne_back(unsigned rs, unsigned rt, size_t from, size_t to) { return mips_bne(rs, rt, (int16_t)((int)to - (int)from - 1)); }

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

int main(void)
{
   struct mips_program p;
   uint32_t m[16], v[COUNT * 4], ints[COUNT];
   static uint32_t out[3][COUNT * 4 + COUNT];
   uint64_t calls[3];
   unsigned native_ops, shared_ops;
   size_t i, loop;
   enum cpu_engine e;
   int failures = 0;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (i = 0; i < 16; ++i)
      m[i] = f2u((float)((int)i % 5 - 2) * 0.75f + (i % 4 == i / 4 ? 1.0f : 0.0f));
   for (i = 0; i < COUNT * 4; ++i)
      v[i] = f2u((float)((int)(i * 37 % 101) - 50) / 7.0f + 0.5f);
   for (i = 0; i < COUNT; ++i)
      ints[i] = (uint32_t)((int)(i * 977) - 30000);

   p.count = 0;
   emit_li(&p, T0, 0x34000000u);
   emit(&p, mips_mtc0(T0, 12));
   emit_li(&p, T0, 0x01000800u);              /* FS | EV */
   emit(&p, mips_ctc1(T0, 31));
   emit_li(&p, A0, 0x80000000u | MATRIX);
   for (i = 0; i < 16; ++i)                    /* matrix in f10..f25 */
      emit(&p, lwc1(10 + (unsigned)i, (int16_t)(4 * i), A0));
   emit_li(&p, A1, 0x80000000u | VECTORS);
   emit_li(&p, A2, 0x80000000u | RESULT);
   emit_li(&p, A3, 0x80000000u | (VECTORS + COUNT * 16));
   loop = p.count;
   emit(&p, lwc1(0, 0, A1));
   emit(&p, lwc1(1, 4, A1));
   emit(&p, lwc1(2, 8, A1));
   emit(&p, lwc1(3, 12, A1));
   for (i = 0; i < 4; ++i) {                   /* row i: f4 = sum m[i][j] * v[j] */
      emit(&p, fop(2, 4, 10 + 4 * (unsigned)i, 0));
      emit(&p, fop(2, 5, 11 + 4 * (unsigned)i, 1));
      emit(&p, fop(0, 4, 4, 5));
      emit(&p, fop(2, 5, 12 + 4 * (unsigned)i, 2));
      emit(&p, fop(0, 4, 4, 5));
      emit(&p, fop(2, 5, 13 + 4 * (unsigned)i, 3));
      emit(&p, fop(0, 26 + (unsigned)i, 4, 5));
   }
   /* the four row results are in f26..f29; normalise: n = sqrt(x*x+y*y+z*z+w*w) */
   emit(&p, fop(2, 6, 26, 26));
   emit(&p, fop(2, 7, 27, 27));
   emit(&p, fop(0, 6, 6, 7));
   emit(&p, fop(2, 7, 28, 28));
   emit(&p, fop(0, 6, 6, 7));
   emit(&p, fop(2, 7, 29, 29));
   emit(&p, fop(0, 6, 6, 7));
   emit(&p, fop(4, 6, 6, 0));                 /* SQRT.S */
   for (i = 0; i < 4; ++i) {
      emit(&p, fop(3, 8, 26 + (unsigned)i, 6));  /* DIV.S */
      emit(&p, swc1(8, (int16_t)(4 * i), A2));
   }
   emit(&p, mips_addiu(A1, A1, 16));
   emit(&p, mips_addiu(A2, A2, 16));
   emit(&p, bne_back(A1, A3, p.count, loop));
   emit(&p, mips_nop());
   /* int -> float -> scaled -> int */
   emit_li(&p, A1, 0x80000000u | INTS);
   emit_li(&p, A3, 0x80000000u | (INTS + COUNT * 4));
   loop = p.count;
   emit(&p, lwc1(0, 0, A1));
   emit(&p, cvt_s_w(1, 0));
   emit(&p, fop(2, 1, 1, 10));                /* scale by m[0] */
   emit(&p, fop(13, 2, 1, 0));                /* TRUNC.W.S */
   emit(&p, swc1(2, 0, A2));
   emit(&p, mips_addiu(A1, A1, 4));
   emit(&p, mips_addiu(A2, A2, 4));
   emit(&p, bne_back(A1, A3, p.count, loop));
   emit(&p, mips_nop());
   emit_stop(&p);

   native_ops = COUNT * (4 * 7 + 7 + 4) + COUNT * 1;    /* ADD/MUL/DIV */
   shared_ops = COUNT * 1 + COUNT * 2;                   /* SQRT, CVT.S.W, TRUNC.W.S */
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      /* each run consumes the queued data */
      cpu_harness_load(MATRIX, m, 16);
      cpu_harness_load(VECTORS, v, COUNT * 4);
      cpu_harness_load(INTS, ints, COUNT);
      fpu_ops_calls = 0;
      if (!cpu_harness_run(e, p.words, p.count, CODE)) {
         printf("FAIL %-18s did not stop\n", cpu_engine_names[e]);
         return 1;
      }
      calls[e] = fpu_ops_calls;
      for (i = 0; i < COUNT * 4 + COUNT; ++i)
         out[e][i] = cpu_harness_read_word(RESULT + 4 * (uint32_t)i);
      printf("     %-18s %u COP1 operations, %" PRIu64 " through the shared implementation\n",
             cpu_engine_names[e], native_ops + shared_ops, calls[e]);
   }
   if (memcmp(out[ENGINE_DYNAREC], out[ENGINE_PURE], sizeof(out[0])) || memcmp(out[ENGINE_CACHED], out[ENGINE_PURE], sizeof(out[0]))) {
      printf("FAIL results differ between engines\n");
      failures++;
   }
   if (calls[ENGINE_PURE] != native_ops + shared_ops) {
      printf("FAIL the pure interpreter made %" PRIu64 " shared calls, want %u\n", calls[ENGINE_PURE], native_ops + shared_ops);
      failures++;
   }
#ifndef DYNAREC_FPU_INLINE
   if (calls[ENGINE_DYNAREC] != shared_ops) {
      printf("FAIL the recompiler made %" PRIu64 " shared calls, want %u (SQRT and conversions only)\n",
             calls[ENGINE_DYNAREC], shared_ops);
      failures++;
   }
#endif
   if (!failures)
      printf("ok   results match; recompiler slow path: %" PRIu64 " of %u operations\n",
             calls[ENGINE_DYNAREC], native_ops + shared_ops);
   return failures ? 1 : 0;
}
