/* The recompiler's inline COP1 paths (ADD/SUB/MUL/DIV, SQRT, ABS/NEG,
 * CVT/TRUNC to word, CVT between formats and from word, the MUL.S zero
 * shortcut, the coprocessor-unusable exits and the direct LWC1/SWC1 RDRAM
 * path) must leave the same state as the pure interpreter. Compares:
 * A. every pair of representative operands (each class and its
 *    boundaries) for every inlined operation, under every rounding mode,
 *    FS on and off, and several enable sets, with fd distinct from and
 *    equal to an input;
 * B. FR=0 with odd and even fs/ft/fd, chained through the register file;
 * C. coprocessor-unusable exits from every inlined operation, in sequence
 *    and in taken and untaken delay slots, retried after the handler sets
 *    CU1, and from LWC1/SWC1 on the direct RDRAM path;
 * D. LWC1/SWC1 address errors, a TLB miss and an SWC1 that rewrites a later
 *    instruction of the running block.
 * The .block_jit variant compares the block JIT with the pure interpreter
 * in every section. It does not run the recompiler and the cached
 * interpreter again as its reference: the plain run already compares them
 * with the interpreter, and the recompiler's runs in section A are nearly
 * all of the plain run's time. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"

extern int64_t reg_cop1_fgr_64[32];

#define CODE 0x00001000u
#define DATA 0x00200000u
#define OUT 0x00300000u
#define LOG 0x00380000u
#define CHUNK 200

static int failures;

/* The engines compared with the pure interpreter: in section A, and in
 * sections B to D (set by main). */
static enum cpu_engine a_engine;
static enum cpu_engine others[2];
static size_t other_count;

static uint32_t mips_ctc1(unsigned rt, unsigned rd) { return 0x44C00000u | (rt << 16) | (rd << 11); }
static uint32_t mips_cfc1(unsigned rt, unsigned rd) { return 0x44400000u | (rt << 16) | (rd << 11); }
static uint32_t mips_dmtc1(unsigned rt, unsigned fs) { return 0x44A00000u | (rt << 16) | (fs << 11); }
static uint32_t mips_dmfc1(unsigned rt, unsigned fs) { return 0x44200000u | (rt << 16) | (fs << 11); }
static uint32_t mips_mtc1(unsigned rt, unsigned fs) { return 0x44800000u | (rt << 16) | (fs << 11); }
static uint32_t mips_mfc1(unsigned rt, unsigned fs) { return 0x44000000u | (rt << 16) | (fs << 11); }
static uint32_t mips_lwc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x31, base, ft, (uint16_t)off); }
static uint32_t mips_swc1(unsigned ft, int16_t off, unsigned base) { return mips_i(0x39, base, ft, (uint16_t)off); }
static uint32_t mips_andi(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0C, rs, rt, imm); }
static uint32_t cop1(unsigned fmt, unsigned ft, unsigned fs, unsigned fd, unsigned funct)
{ return 0x44000000u | (fmt << 21) | (ft << 16) | (fs << 11) | (fd << 6) | funct; }

/* The inlined operations: format, function, number of FPR inputs. */
static const struct { unsigned fmt, funct, inputs; const char *name; } inlined[] = {
   {16, 0, 2, "ADD.S"}, {16, 1, 2, "SUB.S"}, {16, 2, 2, "MUL.S"}, {16, 3, 2, "DIV.S"},
   {17, 0, 2, "ADD.D"}, {17, 1, 2, "SUB.D"}, {17, 2, 2, "MUL.D"}, {17, 3, 2, "DIV.D"},
   {16, 4, 1, "SQRT.S"}, {17, 4, 1, "SQRT.D"}, {16, 5, 1, "ABS.S"}, {17, 5, 1, "ABS.D"},
   {16, 7, 1, "NEG.S"}, {17, 7, 1, "NEG.D"}, {16, 13, 1, "TRUNC.W.S"}, {17, 13, 1, "TRUNC.W.D"},
   {16, 36, 1, "CVT.W.S"}, {17, 36, 1, "CVT.W.D"}, {17, 32, 1, "CVT.S.D"}, {16, 33, 1, "CVT.D.S"},
   {20, 32, 1, "CVT.S.W"}, {20, 33, 1, "CVT.D.W"},
};
#define INLINED (sizeof(inlined) / sizeof(inlined[0]))

static const uint32_t singles[] = {
   0, 0x80000000, 0x3f800000, 0xbf800000, 0x3fc00000, 0x00800000, 0x80800000, 0x00800001,
   0x7f7fffff, 0xff7fffff, 0x00000001, 0x807fffff, 0x00400000, 0x7f800000, 0xff800000,
   0x7f800001, 0x7fbfffff, 0xff800001, 0x7fc00000, 0xffffffff, 0x1f800000, 0x5f000000,
   0x4b800001, 0x34000000, 0x3f800001, 0x4effffff, 0xcf000000, 0xcf000001, 0x4f000000,
   0x00ffffff, 0x0c800000, 0x3effffff,
};
static const uint64_t doubles[] = {
   0, UINT64_C(0x8000000000000000), UINT64_C(0x3ff0000000000000), UINT64_C(0xbff0000000000000),
   UINT64_C(0x3ff8000000000000), UINT64_C(0x0010000000000000), UINT64_C(0x8010000000000000),
   UINT64_C(0x0010000000000001), UINT64_C(0x7fefffffffffffff), UINT64_C(0xffefffffffffffff),
   1, UINT64_C(0x800fffffffffffff), UINT64_C(0x0008000000000000),
   UINT64_C(0x7ff0000000000000), UINT64_C(0xfff0000000000000),
   UINT64_C(0x7ff0000000000001), UINT64_C(0x7ff7ffffffffffff), UINT64_C(0xfff0000000000001),
   UINT64_C(0x7ff8000000000000), UINT64_C(0xffffffffffffffff),
   UINT64_C(0x1ff0000000000000), UINT64_C(0x5fe0000000000000), UINT64_C(0x41dfffffffffffff),
   UINT64_C(0xc1e0000000000000), UINT64_C(0xc1e0000000000001), UINT64_C(0x41e0000000000000),
   UINT64_C(0x41dfffffffc00000), UINT64_C(0x3ff0000000000001), UINT64_C(0x47efffffe0000000),
   UINT64_C(0x47efffffefffffff), UINT64_C(0x47effffff0000000), UINT64_C(0x3810000000000000),
   UINT64_C(0x380fffffffffffff), UINT64_C(0x36a0000000000000), UINT64_C(0xc1e00000001fffff),
   UINT64_C(0xbfe0000000000000),
};
static const int32_t words[] = {
   0, 1, -1, 16777216, -16777216, 16777217, -16777217, INT32_MAX, INT32_MIN, 0x7fffff80, 12345679,
};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* Enables decide which x86 flags leave the inline path (inexact and
 * overflow only when enabled); FS matters only to the shared path. */
static const uint32_t fcsr_configs[] = { 0x0, 0x1000F80, 0x1000080, 0x200 };

struct op { uint32_t word, fcsr; uint64_t a, b; unsigned fd; };
static struct op ops[CHUNK];
static size_t op_count;
static uint32_t out[5][CHUNK * 6];
static size_t total_ops;

static void install_fpe_handler(void)
{
   struct mips_program h;
   h.count = 0;
   emit(&h, mips_cfc1(K0, 31));
   emit(&h, mips_sd(K0, 16, S4));
   emit(&h, mips_ctc1(R0, 31));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_addiu(K1, K1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static int run_chunk(enum cpu_engine e, uint32_t *results)
{
   static uint32_t data[CHUNK * 4];
   struct mips_program p;
   size_t i;
   p.count = 0;
   for (i = 0; i < op_count; ++i) {
      data[4 * i] = (uint32_t)(ops[i].a >> 32);
      data[4 * i + 1] = (uint32_t)ops[i].a;
      data[4 * i + 2] = (uint32_t)(ops[i].b >> 32);
      data[4 * i + 3] = (uint32_t)ops[i].b;
   }
   install_fpe_handler();
   cpu_harness_load(DATA, data, (uint32_t)op_count * 4);
   emit_li(&p, T0, 0x34000000u);
   emit(&p, mips_mtc0(T0, 12));
   emit_li(&p, S5, 0x80000000u | DATA);
   emit_li(&p, S4, 0x80000000u | OUT);
   for (i = 0; i < op_count; ++i) {
      emit_li(&p, T0, ops[i].fcsr);
      emit(&p, mips_ctc1(T0, 31));
      emit(&p, mips_ld(T1, 0, S5));
      emit(&p, mips_ld(T2, 8, S5));
      emit(&p, mips_dmtc1(T3, 6));
      emit(&p, mips_dmtc1(T1, 2));
      emit(&p, mips_dmtc1(T2, 4));
      emit(&p, mips_sd(R0, 16, S4));
      emit(&p, ops[i].word);
      emit(&p, mips_cfc1(T9, 31));
      emit(&p, mips_sd(T9, 0, S4));
      emit(&p, mips_dmfc1(T8, ops[i].fd));
      emit(&p, mips_sd(T8, 8, S4));
      emit(&p, mips_addiu(S5, S5, 16));
      emit(&p, mips_addiu(S4, S4, 24));
   }
   emit_stop(&p);
   cpu_harness_set_gpr(T3, UINT64_C(0xDEADBEEFDEADBEEF));
   if (!cpu_harness_run(e, p.words, p.count, CODE))
      return 0;
   for (i = 0; i < op_count * 6; ++i)
      results[i] = cpu_harness_read_word(OUT + 4 * (uint32_t)i);
   return 1;
}

static void flush_chunk(void)
{
   size_t i;
   if (!op_count)
      return;
   if (!run_chunk(ENGINE_PURE, out[ENGINE_PURE]) || !run_chunk(a_engine, out[a_engine])) {
      printf("FAIL A: a chunk did not stop\n");
      failures++;
      op_count = 0;
      return;
   }
   for (i = 0; i < op_count; ++i) {
      const uint32_t *x = &out[a_engine][6 * i], *y = &out[ENGINE_PURE][6 * i];
      if (memcmp(x, y, 24) && failures++ < 40)
         printf("FAIL A op 0x%08x fd %u FCSR-in 0x%08x fs 0x%016llx ft 0x%016llx: %s FCSR %08x fd %08x%08x exc %08x"
                ", pure FCSR %08x fd %08x%08x exc %08x\n",
                ops[i].word, ops[i].fd, ops[i].fcsr, (unsigned long long)ops[i].a, (unsigned long long)ops[i].b,
                cpu_engine_names[a_engine], x[1], x[2], x[3], x[5], y[1], y[2], y[3], y[5]);
   }
   total_ops += op_count;
   op_count = 0;
}

static void add_op(uint32_t word, uint32_t fcsr, uint64_t a, uint64_t b, unsigned fd)
{
   ops[op_count].word = word;
   ops[op_count].fcsr = fcsr;
   ops[op_count].a = a;
   ops[op_count].b = b;
   ops[op_count].fd = fd;
   if (++op_count == CHUNK)
      flush_chunk();
}

static void section_a(void)
{
   size_t k, c, i, j;
   for (k = 0; k < INLINED; ++k) {
      const unsigned fmt = inlined[k].fmt;
      const size_t n = fmt == 16 ? COUNT(singles) : fmt == 17 ? COUNT(doubles) : COUNT(words);
      for (c = 0; c < COUNT(fcsr_configs); ++c)
         for (i = 0; i < n * 4; ++i) {
            const uint32_t fcsr = fcsr_configs[c] | (uint32_t)(i & 3);
            const size_t ia = i / 4;
            const uint64_t a = fmt == 16 ? singles[ia] : fmt == 17 ? doubles[ia] : (uint32_t)words[ia];
            if (inlined[k].inputs == 1) {
               const unsigned fd = (i & 4) ? 2 : 6;
               add_op(cop1(fmt, 0, 2, fd, inlined[k].funct), fcsr, a, 0, fd);
            } else
               for (j = 0; j < n; ++j) {
                  const uint64_t b = fmt == 16 ? singles[j] : doubles[j];
                  const unsigned fd = ((i + j) % 5 == 0) ? 4 : 6;
                  add_op(cop1(fmt, 4, 2, fd, inlined[k].funct), fcsr, a, b, fd);
               }
         }
   }
   flush_chunk();
   printf("%s A: %zu operations compared\n", failures ? "done" : "ok  ", total_ops);
}

/* B: FR=0. Registers 0..15 are seeded with mixed operands through 64-bit
 * transfers under FR=1, then each operation names odd and even registers. */
static uint64_t rng = UINT64_C(0x243F6A8885A308D3);
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static int section_b_run(enum cpu_engine e, uint32_t *log, int64_t *file, const uint32_t *words_in, size_t n)
{
   struct mips_program p;
   size_t i;
   p.count = 0;
   install_fpe_handler();
   emit_li(&p, T0, 0x34000000u);
   emit(&p, mips_mtc0(T0, 12));
   for (i = 0; i < 32; ++i) {
      uint64_t v = i % 3 == 0 ? ((uint64_t)singles[(i * 7) % COUNT(singles)] << 32) | singles[(i * 5) % COUNT(singles)]
                              : doubles[(i * 11) % COUNT(doubles)];
      emit_li(&p, T1, (uint32_t)(v >> 32));
      emit(&p, mips_r(0, T1, T1, 0, 0x3C));           /* dsll32 t1, t1, 0 */
      emit_li(&p, T2, (uint32_t)v);
      emit(&p, mips_r(0, T2, T2, 0, 0x3C));           /* dsll32 t2, t2, 0 */
      emit(&p, mips_r(0, T2, T2, 0, 0x3E));           /* dsrl32 t2, t2, 0 */
      emit(&p, mips_or(T1, T1, T2));
      emit(&p, mips_dmtc1(T1, (unsigned)i));
   }
   emit_li(&p, T0, 0x30000000u);
   emit(&p, mips_mtc0(T0, 12));
   emit_li(&p, S4, 0x80000000u | OUT);
   for (i = 0; i < n; ++i) {
      emit(&p, mips_sd(R0, 16, S4));
      emit_li(&p, T0, (uint32_t)(i & 3));
      emit(&p, mips_ctc1(T0, 31));
      emit(&p, words_in[i]);
      emit(&p, mips_cfc1(T9, 31));
      emit(&p, mips_sd(T9, 0, S4));
      emit(&p, mips_mfc1(T8, (words_in[i] >> 6) & 31));
      emit(&p, mips_sd(T8, 8, S4));
      emit(&p, mips_addiu(S4, S4, 24));
   }
   emit_stop(&p);
   if (!cpu_harness_run(e, p.words, p.count, CODE))
      return 0;
   for (i = 0; i < n * 6; ++i)
      log[i] = cpu_harness_read_word(OUT + 4 * (uint32_t)i);
   memcpy(file, reg_cop1_fgr_64, sizeof(reg_cop1_fgr_64));
   return 1;
}

static void section_b(void)
{
   static uint32_t prog[300], log[5][300 * 6];
   static int64_t file[5][32];
   int pass, mismatches = 0;
   for (pass = 0; pass < 20; ++pass) {
      size_t i, o;
      enum cpu_engine e;
      for (i = 0; i < 300; ++i) {
         const unsigned k = (unsigned)(next() % INLINED);
         const unsigned fs = (unsigned)(next() % 8), ft = (unsigned)(next() % 8), fd = (unsigned)(next() % 8);
         prog[i] = cop1(inlined[k].fmt, inlined[k].inputs == 2 ? ft : 0, fs, fd, inlined[k].funct);
      }
      for (o = 0; o <= other_count; ++o) {
         e = o ? others[o - 1] : ENGINE_PURE;
         if (!section_b_run(e, log[e], file[e], prog, 300)) {
            printf("FAIL B %s pass %d did not stop\n", cpu_engine_names[e], pass);
            failures++;
            return;
         }
      }
      for (o = 0; o < other_count; ++o) {
         e = others[o];
         if (memcmp(log[e], log[ENGINE_PURE], sizeof(log[e]))) {
            for (i = 0; i < 300; ++i)
               if (memcmp(&log[e][6 * i], &log[ENGINE_PURE][6 * i], 24)) {
                  if (mismatches++ < 10)
                     printf("FAIL B %s pass %d op %zu 0x%08x: FCSR %08x fd-word %08x exc %08x, pure %08x %08x %08x\n",
                            cpu_engine_names[e], pass, i, prog[i], log[e][6 * i + 1], log[e][6 * i + 3],
                            log[e][6 * i + 5], log[ENGINE_PURE][6 * i + 1], log[ENGINE_PURE][6 * i + 3],
                            log[ENGINE_PURE][6 * i + 5]);
                  break;
               }
         }
         if (memcmp(file[e], file[ENGINE_PURE], sizeof(file[e])) && mismatches++ < 10)
            printf("FAIL B %s pass %d: final FPR file differs\n", cpu_engine_names[e], pass);
      }
   }
   failures += mismatches;
   printf("%s B: FR=0 odd/even registers, 6000 operations\n", mismatches ? "FAIL" : "ok  ");
}

/* C/D: a handler that logs Cause, EPC and BadVAddr through gp, sets CU1 and
 * retries after a coprocessor-unusable exception, and skips the faulting
 * instruction after any other exception. */
static void install_logging_handler(void)
{
   struct mips_program h;
   size_t skip;
   h.count = 0;
   emit(&h, mips_mfc0(K0, 13));
   emit(&h, mips_sw(K0, 0, GP));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_sw(K1, 4, GP));
   emit(&h, mips_mfc0(K1, 8));
   emit(&h, mips_sw(K1, 8, GP));
   emit(&h, mips_addiu(GP, GP, 16));
   emit(&h, mips_andi(K0, K0, 0x7c));
   emit(&h, mips_addiu(K0, K0, -44));
   skip = emit(&h, 0);
   emit(&h, mips_nop());
   emit(&h, mips_mfc0(K0, 12));
   emit(&h, mips_lui(K1, 0x2000));
   emit(&h, mips_or(K0, K0, K1));
   emit(&h, mips_mtc0(K0, 12));
   emit(&h, mips_eret());
   h.words[skip] = mips_bne(K0, R0, (int16_t)(h.count - skip - 1));
   emit(&h, mips_mfc0(K1, 14));
   emit(&h, mips_addiu(K1, K1, 4));
   emit(&h, mips_mtc0(K1, 14));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
   cpu_harness_load(0x000, h.words, h.count);
}

#define C_LOG_WORDS 2048
static uint32_t c_log[5][C_LOG_WORDS];
static int64_t c_file[5][32];
static uint64_t c_gpr[5][32];

static int run_logged(enum cpu_engine e, const struct mips_program *p)
{
   size_t i;
   install_logging_handler();
   cpu_harness_set_gpr(GP, (uint64_t)(int64_t)(int32_t)(0x80000000u | LOG));
   cpu_harness_set_gpr(S6, (uint64_t)(int64_t)(int32_t)(0x80000000u | DATA));
   if (!cpu_harness_run(e, p->words, p->count, CODE))
      return 0;
   for (i = 0; i < C_LOG_WORDS; ++i)
      c_log[e][i] = cpu_harness_read_word(LOG + 4 * (uint32_t)i);
   memcpy(c_file[e], reg_cop1_fgr_64, sizeof(reg_cop1_fgr_64));
   for (i = 0; i < 32; ++i)
      c_gpr[e][i] = cpu_harness_gpr((unsigned)i);
   return 1;
}

static void compare_logged(const char *what, const struct mips_program *p)
{
   enum cpu_engine e;
   size_t o;
   int bad = 0;
   for (o = 0; o <= other_count; ++o) {
      e = o ? others[o - 1] : ENGINE_PURE;
      if (!run_logged(e, p)) {
         printf("FAIL %s: %s did not stop\n", what, cpu_engine_names[e]);
         failures++;
         return;
      }
   }
   for (o = 0; o < other_count; ++o) {
      size_t i;
      e = others[o];
      for (i = 0; i < C_LOG_WORDS; ++i)
         if (c_log[e][i] != c_log[ENGINE_PURE][i]) {
            printf("FAIL %s %s: log word %zu (entry %zu field %zu) 0x%08x, pure 0x%08x\n", what,
                   cpu_engine_names[e], i, i / 4, i % 4, c_log[e][i], c_log[ENGINE_PURE][i]);
            bad++;
            break;
         }
      if (memcmp(c_file[e], c_file[ENGINE_PURE], sizeof(c_file[e]))) {
         printf("FAIL %s %s: FPR file differs\n", what, cpu_engine_names[e]);
         bad++;
      }
      for (i = 1; i < 32; ++i)
         if (i != K0 && i != K1 && c_gpr[e][i] != c_gpr[ENGINE_PURE][i]) {
            printf("FAIL %s %s: GPR %zu 0x%016llx, pure 0x%016llx\n", what, cpu_engine_names[e], i,
                   (unsigned long long)c_gpr[e][i], (unsigned long long)c_gpr[ENGINE_PURE][i]);
            bad++;
            break;
         }
   }
   failures += bad;
   printf("%s %s\n", bad ? "FAIL" : "ok  ", what);
}

static void emit_cu1_off(struct mips_program *p)
{
   emit_li(p, T0, 0x14000000u); /* CU0 | FR */
   emit(p, mips_mtc0(T0, 12));
}

static void section_c(void)
{
   struct mips_program p;
   size_t k;
   int placement;
   for (placement = 0; placement < 3; ++placement) {
      p.count = 0;
      emit_li(&p, T0, 0x34000000u);
      emit(&p, mips_mtc0(T0, 12));
      emit_li(&p, T1, 0x3fc00000u);
      emit(&p, mips_dmtc1(T1, 2));
      emit(&p, mips_dmtc1(T1, 4));
      for (k = 0; k < INLINED; ++k) {
         const uint32_t op = cop1(inlined[k].fmt, 4, 2, 6, inlined[k].funct);
         emit_cu1_off(&p);
         emit(&p, mips_addiu(S7, S7, 1));        /* a dirty cached GPR across the exit */
         if (placement == 0)
            emit(&p, op);
         else {
            emit(&p, placement == 1 ? mips_beq(R0, R0, 1) : mips_bne(R0, R0, 1));
            emit(&p, op);
         }
         emit(&p, mips_addiu(S7, S7, 1));
         emit(&p, mips_dmfc1(T8, 6));
         emit(&p, mips_sd(T8, 0, S6));
         emit(&p, mips_addiu(S6, S6, 8));
      }
      /* LWC1/SWC1 on the direct path, base and another GPR dirty. */
      emit_cu1_off(&p);
      emit(&p, mips_addiu(S6, S6, 8));
      emit(&p, mips_addiu(S7, S7, 1));
      emit(&p, mips_swc1(6, -8, S6));
      emit(&p, mips_addiu(S7, S7, 1));
      emit_cu1_off(&p);
      emit(&p, mips_addiu(S6, S6, 8));
      emit(&p, mips_lwc1(9, -16, S6));
      emit(&p, mips_addiu(S7, S7, 1));
      emit_stop(&p);
      compare_logged(placement == 0 ? "C: CU1 exits in sequence" :
                     placement == 1 ? "C: CU1 exits in taken delay slots" : "C: CU1 exits in untaken delay slots", &p);
   }
}

static void section_d(void)
{
   struct mips_program p;
   size_t patch;
   p.count = 0;
   emit_li(&p, T0, 0x34000000u);
   emit(&p, mips_mtc0(T0, 12));
   /* Misaligned and mapped addresses. */
   emit(&p, mips_lwc1(1, 2, S6));
   emit(&p, mips_swc1(1, 1, S6));
   emit_li(&p, T1, 0x00400000u);                   /* kuseg, no TLB entry */
   emit(&p, mips_lwc1(1, 0, T1));
   emit(&p, mips_swc1(1, 4, T1));
   /* kseg1 alias and FR=0 odd register. */
   emit_li(&p, T1, 0xA0000000u | DATA);
   emit_li(&p, T2, 0x12345678u);
   emit(&p, mips_sw(T2, 0, T1));
   emit_li(&p, T0, 0x30000000u);
   emit(&p, mips_mtc0(T0, 12));
   emit(&p, mips_lwc1(3, 0, T1));
   emit(&p, mips_lwc1(2, 0, S6));
   emit(&p, mips_swc1(3, 8, S6));
   emit(&p, mips_lw(S0, 8, S6));
   emit(&p, mips_mfc1(S1, 2));
   emit(&p, mips_dmfc1(S2, 2));
   /* SWC1 rewrites a NOP further in this block with ADDIU v0, v0, 1. */
   emit_li(&p, T2, mips_addiu(V0, V0, 1));
   emit(&p, mips_mtc1(T2, 5));
   emit_li(&p, T3, 0x80000000u | CODE);
   patch = p.count + 3;
   emit(&p, mips_swc1(5, (int16_t)(patch * 4), T3));
   emit(&p, mips_addiu(V1, V1, 1));
   emit(&p, mips_addiu(V1, V1, 1));
   emit(&p, mips_nop());                           /* patch */
   emit(&p, mips_addiu(V1, V1, 1));
   emit_stop(&p);
   if (p.count - 5 != patch) {
      printf("FAIL D: patch index\n");
      failures++;
   }
   compare_logged("D: LWC1/SWC1 address errors, TLB miss, kseg1, FR=0, code store", &p);
   if (c_gpr[a_engine][V0] != 1) {
      printf("FAIL D: the instruction stored by SWC1 ran %llu times under %s, want 1\n",
             (unsigned long long)c_gpr[a_engine][V0], cpu_engine_names[a_engine]);
      failures++;
   }
}

int main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   if (cpu_harness_claim_block_jit_variant()) {
      a_engine = ENGINE_BLOCK_JIT;
      others[0] = ENGINE_BLOCK_JIT;
      other_count = 1;
   } else {
      a_engine = ENGINE_DYNAREC;
      others[0] = ENGINE_CACHED;
      others[1] = ENGINE_DYNAREC;
      other_count = 2;
   }
   section_a();
   section_b();
   section_c();
   section_d();
   return failures ? 1 : 0;
}
