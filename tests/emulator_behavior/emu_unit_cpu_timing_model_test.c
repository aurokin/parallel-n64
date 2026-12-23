/* The diagnostic timing instrument (r4300/cpu_timing_instrument.h) restates
 * the console's measured cycle counts. Each case below names the published
 * measurement or document it comes from (docs/CPU_TIMING_INSTRUMENT.md):
 *   [systemtest] n64-systemtest's timing build, expectations measured on a
 *                console (src/tests/timing/mod.rs, cache.rs);
 *   [accu64]     Accu64, bounds from an original console (src/memory/memory.c);
 *   [manual]     NEC VR4300 User's Manual U10504E.
 *
 * A sequence is timed the way n64-systemtest times it: the same program runs
 * with the sequence and with NOPs in its place, so both runs fetch from the
 * same cache lines, and the difference is the sequence's cost. */
#include <stdio.h>
#include <string.h>

#include "r4300/cpu_timing_instrument.h"
#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define DATA 0x80100000u          /* kseg0, cached */
#define UNCACHED 0xA0100000u      /* kseg1 alias of the same RDRAM */

static int failures;

static uint32_t mips_mtc1(unsigned rt, unsigned fs) { return (0x11u << 26) | (4u << 21) | (rt << 16) | (fs << 11); }
static uint32_t mips_fpu(unsigned fmt, unsigned ft, unsigned fs, unsigned fd, unsigned fn)
{ return (0x11u << 26) | (fmt << 21) | (ft << 16) | (fs << 11) | (fd << 6) | fn; }
enum { FMT_S = 16, FMT_D = 17 };
enum { F_ADD = 0, F_MUL = 2, F_DIV = 3, F_SQRT = 4, F_MOV = 6, F_TRUNC_W = 13, F_CVT_S = 32, F_CVT_D = 33, F_C_LT = 60 };

struct run
{
   struct cpu_timing_window with, without;
};

/* Registers every sequence may use: v1 = DATA, s0 = UNCACHED, and f2 = 1.5,
 * f4 = 2.5, f6 = 0, f8 = 2 (a power of two), f10/f12 = 1.5/2.5 as doubles. */
static void emit_common(struct mips_program *p)
{
   emit_li(p, V1, DATA);
   emit_li(p, S0, UNCACHED);
   emit_li(p, T0, 0x3FC00000u);
   emit(p, mips_mtc1(T0, 2));
   emit_li(p, T0, 0x40200000u);
   emit(p, mips_mtc1(T0, 4));
   emit(p, mips_mtc1(R0, 6));
   emit_li(p, T0, 0x40000000u);
   emit(p, mips_mtc1(T0, 8));
   emit(p, mips_fpu(FMT_S, 0, 2, 10, F_CVT_D));
   emit(p, mips_fpu(FMT_S, 0, 4, 12, F_CVT_D));
}

static int run_program(const uint32_t *setup, size_t nsetup, const uint32_t *body, size_t nbody,
                       int with_body, struct cpu_timing_window *out)
{
   struct mips_program p;
   size_t i;

   p.count = 0;
   emit_common(&p);
   for (i = 0; i < nsetup; ++i)
      emit(&p, setup[i]);
   /* The sequence starts an instruction cache line (after at least one NOP,
    * which ends the setup's interlocks), so that a sequence of up to eight
    * words meets no line fill of its own. */
   do
      emit(&p, mips_nop());
   while ((CODE + 4 * p.count) & 31);
   for (i = 0; i < nbody; ++i)
      emit(&p, with_body ? body[i] : mips_nop());
   emit(&p, mips_nop());
   emit_stop(&p);
   cpu_timing_reset();
   if (!cpu_harness_run(ENGINE_PURE, p.words, p.count, CODE))
      return 0;
   cpu_timing_snapshot(out);
   return 1;
}

static int measure(const uint32_t *setup, size_t nsetup, const uint32_t *body, size_t nbody,
                   struct run *r)
{
   return run_program(setup, nsetup, body, nbody, 1, &r->with)
       && run_program(setup, nsetup, body, nbody, 0, &r->without);
}

static void report(const char *name, int ok, long long got, long long want)
{
   printf("%s %s: %lld, expected %lld\n", ok ? "ok  " : "FAIL", name, got, want);
   failures += !ok;
}

/* PClock the sequence takes: its extra cycles over NOPs plus one per word. */
static void expect_cycles(const char *name, const uint32_t *setup, size_t nsetup,
                          const uint32_t *body, size_t nbody, long long want)
{
   struct run r;
   long long got = -1;

   if (measure(setup, nsetup, body, nbody, &r))
      got = (long long)cpu_timing_window_pclock(&r.with)
          - (long long)cpu_timing_window_pclock(&r.without) + (long long)nbody;
   report(name, got == want, got, want);
   if (got != want && got >= 0)
   {
      /* Which buckets the unexpected cycles went to. */
      static const char *const names[CT_B_COUNT] = {
         "base", "nullified", "icache_fill", "itlb", "uncached_fetch", "dcache_fill",
         "uncached_read", "write_buffer", "load_interlock", "store_busy", "mult_div",
         "fpu", "fpu_interlock", "cop0", "cache_op", "exception" };
      int b;
      for (b = 0; b < CT_B_COUNT; ++b)
         if (r.with.bucket[b] != r.without.bucket[b])
            printf("       %s %+lld\n", names[b],
                   (long long)r.with.bucket[b] - (long long)r.without.bucket[b]);
   }
}

static long long event_delta(const struct run *r, enum cpu_timing_event e)
{
   return (long long)r->with.event[e] - (long long)r->without.event[e];
}

static long long bucket_delta(const struct run *r, enum cpu_timing_bucket b)
{
   return (long long)r->with.bucket[b] - (long long)r->without.bucket[b];
}

#define N(a) (sizeof(a) / sizeof((a)[0]))
#define CYCLES(name, setup, body, want) expect_cycles(name, setup, N(setup), body, N(body), want)

static const uint32_t warm[] = { 0x8C600000u /* lw zero, 0(v1) */ };

static void test_memory(void)
{
   /* [systemtest] "Timing: Cached loads and store (with warm cache)": 1. */
   static const uint32_t lw[] = { 0x8C600000u }, sb[] = { 0xA0600000u }, sd[] = { 0xFC600000u };
   /* [systemtest] "Timing: Load Miss": the line 8 KiB away has the same
    * index, so the load misses; median 41 with VI off. */
   static const uint32_t evict[] = { 0x8C602000u /* lw zero, 0x2000(v1) */ };
   /* [systemtest] "Timing: Load from uncached": median 32; systembench reads
    * 34 against 3 for a cached load, and 37 for a doubleword. */
   static const uint32_t lw_uncached[] = { 0x8E000000u /* lw zero, 0(s0) */ };
   static const uint32_t ld_uncached[] = { 0xDE000000u /* ld zero, 0(s0) */ };
   /* [systemtest] "Timing: 4 element write-buffer for uncached memory":
    * four stores take one cycle each. The four divides (37 each) let the
    * buffer drain before the harness's own stop store, a fifth one. */
   static const uint32_t sb4[] = { 0xA2000000u, 0xA2000000u, 0xA2000000u, 0xA2000000u,
                                   0x0000001Au, 0x0000001Au, 0x0000001Au, 0x0000001Au };
   /* [manual] 4.9: a fifth uncached store waits for an entry; 12.x: an
    * uncached read empties the buffer first. */
   static const uint32_t sb5[] = { 0xA2000000u, 0xA2000000u, 0xA2000000u, 0xA2000000u, 0xA2000000u,
                                   0x0000001Au, 0x0000001Au, 0x0000001Au, 0x0000001Au };
   static const uint32_t sb_then_lw[] = { 0xA2000000u, 0x8E000000u };
   struct run r;

   CYCLES("cached LW, warm", warm, lw, 1);
   CYCLES("cached SB, warm", warm, sb, 1);
   CYCLES("cached SD, warm", warm, sd, 1);
   CYCLES("LW missing the data cache", evict, lw, 41);
   CYCLES("LW from kseg1 RDRAM", warm, lw_uncached, 32);
   CYCLES("LD from kseg1 RDRAM", warm, ld_uncached, 35);
   CYCLES("four SB to kseg1, then four DIV", warm, sb4, 4 + 4 * 37);

   if (measure(warm, N(warm), sb5, N(sb5), &r))
      report("fifth uncached store finds the write buffer full",
             event_delta(&r, CT_E_WRITE_BUFFER_FULL) == 1 && bucket_delta(&r, CT_B_WRITE_BUFFER) > 0,
             event_delta(&r, CT_E_WRITE_BUFFER_FULL), 1);
   if (measure(warm, N(warm), sb_then_lw, N(sb_then_lw), &r))
      report("uncached load waits for the buffered store",
             event_delta(&r, CT_E_WRITE_BUFFER_FLUSH) == 1 && bucket_delta(&r, CT_B_WRITE_BUFFER) > 0,
             event_delta(&r, CT_E_WRITE_BUFFER_FLUSH), 1);
}

static void test_interlocks(void)
{
   /* [systemtest] "Timing: CPU register dependency": the pair's cycles. */
   static const struct { const char *name; uint32_t a, b; long long cycles; } pairs[] = {
      { "ORI a3; ADDIU t0, a3", 0x3407007Bu, 0x24E80000u, 2 },
      { "LB a2; ADDIU a3, a2", 0x80660000u, 0x24C70000u, 3 },
      { "LB a2; ADDIU t0, a3", 0x80660000u, 0x24E80000u, 2 },
      { "LB zero; ADDIU a3, zero", 0x80600000u, 0x24070000u, 2 },
      { "LB a2; LUI a2", 0x80660000u, 0x3C060000u, 3 },
      { "LD t3; LD t3", 0xDC6B0000u, 0xDC6B0000u, 3 },
      { "LD t3; LD t4", 0xDC6B0000u, 0xDC6C0000u, 2 },
      { "LD t3; LWC1 f11", 0xDC6B0000u, 0xC46B0000u, 2 },
      { "MFC0 a2, Count; ADDIU a3, a2", 0x40064800u, 0x24C70000u, 3 },
      { "MFC0 a2, Count; ADDIU a3, a3", 0x40064800u, 0x24E70000u, 2 },
      { "MFLO a2; ADDIU a3, a2", 0x00003012u, 0x24C70000u, 2 },
      /* MTC0 takes two cycles and its rs field, 4, counts as a register. */
      { "LB a0; MTC0 zero, 7", 0x80640000u, 0x40803800u, 4 },
      { "LB a1; MTC0 zero, 7", 0x80650000u, 0x40803800u, 3 },
      /* A load, then CACHE Index_Load_Tag (D): 7; its operation field, 5,
       * counts as a register too. */
      { "LD t4; CACHE 5", 0xDC6C0000u, 0xBC650000u, 7 },
      { "LD a1; CACHE 5", 0xDC650000u, 0xBC650000u, 8 },
   };
   /* [manual] 4.6.7: a cache access right after a cached store waits one
    * cycle for the store's write. */
   static const uint32_t sw_lw[] = { 0xAC600000u, 0x8C600000u };
   static const uint32_t sw_nop_lw[] = { 0xAC600000u, 0, 0x8C600000u };
   size_t i;

   for (i = 0; i < N(pairs); ++i)
   {
      const uint32_t body[2] = { pairs[i].a, pairs[i].b };
      expect_cycles(pairs[i].name, warm, N(warm), body, 2, pairs[i].cycles);
   }
   CYCLES("SW; LW (cached)", warm, sw_lw, 3);
   CYCLES("SW; NOP; LW (cached)", warm, sw_nop_lw, 3);
}

static void test_multi_cycle(void)
{
   /* [systemtest] "Timing: Individual instructions (CPU)" and [manual]
    * table 3-12. */
   static const uint32_t mult[] = { 0x00000018u }, dmult[] = { 0x0000001Cu };
   static const uint32_t div[] = { 0x0000001Au }, ddiv[] = { 0x0000001Eu };
   static const uint32_t mult_mflo[] = { 0x00000018u, 0x00003012u };
   static const uint32_t mtc0[] = { 0x40803800u };
   /* [systemtest] "Timing: COP1 instruction", [manual] table 7-14. */
   const uint32_t add_s[] = { mips_fpu(FMT_S, 4, 2, 0, F_ADD) };
   const uint32_t add_s_zero[] = { mips_fpu(FMT_S, 6, 2, 0, F_ADD) };
   const uint32_t mul_s[] = { mips_fpu(FMT_S, 4, 2, 0, F_MUL) };
   const uint32_t mul_s_power[] = { mips_fpu(FMT_S, 8, 2, 0, F_MUL) };
   const uint32_t div_s[] = { mips_fpu(FMT_S, 4, 2, 0, F_DIV) };
   const uint32_t sqrt_s[] = { mips_fpu(FMT_S, 0, 2, 0, F_SQRT) };
   const uint32_t mul_d[] = { mips_fpu(FMT_D, 12, 10, 0, F_MUL) };
   const uint32_t div_d[] = { mips_fpu(FMT_D, 12, 10, 0, F_DIV) };
   const uint32_t cvt_s_d[] = { mips_fpu(FMT_D, 0, 10, 0, F_CVT_S) };
   const uint32_t cvt_d_s[] = { mips_fpu(FMT_S, 0, 2, 0, F_CVT_D) };
   const uint32_t trunc[] = { mips_fpu(FMT_S, 0, 2, 0, F_TRUNC_W) };
   const uint32_t mov_s[] = { mips_fpu(FMT_S, 0, 2, 0, F_MOV) };
   const uint32_t c_lt[] = { mips_fpu(FMT_S, 4, 2, 0, F_C_LT) };
   /* [systemtest] "Timing: COP1 register dependency". */
   const uint32_t add_add[] = { mips_fpu(FMT_S, 4, 2, 0, F_ADD), mips_fpu(FMT_S, 4, 2, 14, F_ADD) };
   const uint32_t add_use[] = { mips_fpu(FMT_S, 4, 2, 0, F_ADD), mips_fpu(FMT_S, 4, 0, 14, F_ADD) };
   const uint32_t mov_use[] = { mips_fpu(FMT_S, 0, 2, 0, F_MOV), mips_fpu(FMT_S, 0, 0, 14, F_MOV) };

   CYCLES("MULT", warm, mult, 5);
   CYCLES("DMULT", warm, dmult, 8);
   CYCLES("DIV", warm, div, 37);
   CYCLES("DDIV", warm, ddiv, 69);
   CYCLES("MULT; MFLO", warm, mult_mflo, 6);
   CYCLES("MTC0", warm, mtc0, 2);
   CYCLES("ADD.S", warm, add_s, 3);
   CYCLES("ADD.S with a zero operand", warm, add_s_zero, 2);
   CYCLES("MUL.S", warm, mul_s, 5);
   CYCLES("MUL.S by a power of two", warm, mul_s_power, 2);
   CYCLES("DIV.S", warm, div_s, 29);
   CYCLES("SQRT.S", warm, sqrt_s, 29);
   CYCLES("MUL.D", warm, mul_d, 8);
   CYCLES("DIV.D", warm, div_d, 58);
   CYCLES("CVT.S.D", warm, cvt_s_d, 2);
   CYCLES("CVT.D.S", warm, cvt_d_s, 1);
   CYCLES("TRUNC.W.S", warm, trunc, 5);
   CYCLES("MOV.S", warm, mov_s, 1);
   CYCLES("C.LT.S", warm, c_lt, 1);
   CYCLES("ADD.S; ADD.S (no dependency)", warm, add_add, 6);
   CYCLES("ADD.S; ADD.S using the sum", warm, add_use, 7);
   CYCLES("MOV.S; MOV.S using the copy", warm, mov_use, 3);
}

static void test_branches_and_exceptions(void)
{
   /* [systemtest] "Timing: Likely branch has to count the skipped
    * instruction": NOP; BEQL not taken; skipped slot; NOP is 4 cycles. */
   static const uint32_t likely[] = { 0, 0x50600001u /* beql v1, zero, +1 */, 0, 0 };
   static const uint32_t syscall[] = { 0x0000000Cu };
   static const uint32_t unmapped[] = { 0x8C0D0000u /* lw t5, 0(zero) */ };
   struct mips_program h;
   struct run r;

   if (measure(warm, N(warm), likely, N(likely), &r))
   {
      const long long cycles = (long long)cpu_timing_window_pclock(&r.with)
                             - (long long)cpu_timing_window_pclock(&r.without) + 4;
      report("NOP; BEQL not taken; slot; NOP",
             cycles == 4 && r.with.nullified == 1
             && r.with.instructions + 1 == r.without.instructions, cycles, 4);
   }

   /* [systemtest] "Timing: Exceptions": SYSCALL reaches its handler after 5
    * cycles, a faulting load after 6. */
   h.count = 0;
   emit_stop(&h);
   cpu_harness_load(0x180, h.words, h.count);
   if (run_program(warm, N(warm), syscall, 1, 1, &r.with))
      report("SYSCALL entry", r.with.bucket[CT_B_EXCEPTION] == 4
             && r.with.event[CT_E_EXCEPTION_SYSCALL_BREAK] == 1,
             (long long)r.with.bucket[CT_B_EXCEPTION] + 1, 5);
   cpu_harness_load(0x000, h.words, h.count);
   cpu_harness_load(0x180, h.words, h.count);
   if (run_program(warm, N(warm), unmapped, 1, 1, &r.with))
      report("TLB refill entry", r.with.bucket[CT_B_EXCEPTION] == 5
             && r.with.event[CT_E_EXCEPTION_TLB] == 1
             && r.with.event[CT_E_DCACHE_LOAD] == 1,   /* the warm-up load only */
             (long long)r.with.bucket[CT_B_EXCEPTION] + 1, 6);
}

/* Runs `p` cold and returns its window. */
static int run_cold(const struct mips_program *p, struct cpu_timing_window *w)
{
   cpu_timing_reset();
   if (!cpu_harness_run(ENGINE_PURE, p->words, p->count, CODE))
      return 0;
   cpu_timing_snapshot(w);
   return 1;
}

/* [systemtest] "Timing: Data cache Size": 8 KiB of 16-byte lines written
 * twice misses only the first time round; 16 KiB misses every time. */
static void test_data_cache_size(void)
{
   static const struct { unsigned bytes; long long misses; } cases[] = {
      { 2048, 128 }, { 8192, 512 }, { 16384, 2048 },
   };
   size_t i;

   for (i = 0; i < N(cases); ++i)
   {
      struct mips_program p;
      struct cpu_timing_window w;
      size_t outer, inner;
      char name[64];

      p.count = 0;
      emit_li(&p, V1, DATA);
      emit(&p, mips_ori(T2, R0, 2));
      outer = p.count;
      emit(&p, mips_ori(T0, R0, (uint16_t)cases[i].bytes));
      emit(&p, mips_or(T1, V1, R0));
      inner = p.count;
      emit(&p, mips_addiu(T0, T0, -16));
      emit(&p, mips_sw(R0, 0, T1));
      emit(&p, mips_bne(T0, R0, (int16_t)((int)inner - (int)p.count - 1)));
      emit(&p, mips_addiu(T1, T1, 16));
      emit(&p, mips_addiu(T2, T2, -1));
      emit(&p, mips_bne(T2, R0, (int16_t)((int)outer - (int)p.count - 1)));
      emit(&p, mips_nop());
      emit_stop(&p);
      snprintf(name, sizeof(name), "store misses writing %u bytes twice", cases[i].bytes);
      if (run_cold(&p, &w))
         report(name, (long long)w.event[CT_E_DCACHE_STORE_MISS] == cases[i].misses,
                (long long)w.event[CT_E_DCACHE_STORE_MISS], cases[i].misses);
      else
         report(name, 0, -1, cases[i].misses);
   }
}

/* 64 accesses back to back, timed as [accu64] times them: the same code runs
 * in two states and the difference is compared with the console's range, which
 * has refresh off and nothing else on the bus. */
enum lines { LINES_HIT, LINES_CLEAN_VICTIM, LINES_DIRTY_VICTIM };
enum { TRAIN_ACCESSES = 64 };

struct train
{
   uint32_t op;         /* at offset 0 from t7 */
   unsigned step;       /* bytes from one access to the next */
   uint32_t base;
};

static long long run_train(const struct train *t, enum lines state)
{
   struct mips_program p;
   struct cpu_timing_window with, without;
   unsigned pass, i;

   for (pass = 0; pass < 2; ++pass)   /* 0: up to the train, 1: with it */
   {
      p.count = 0;
      for (i = 0; i < TRAIN_ACCESSES && t->base < UNCACHED; ++i)
      {
         emit_li(&p, T0, t->base + i * t->step);
         if (state == LINES_HIT)
            emit(&p, mips_lw(R0, 0, T0));
         else
         {
            emit(&p, mips_lw(R0, 0x2000, T0));
            if (state == LINES_DIRTY_VICTIM)
               emit(&p, mips_sw(R0, 0x2000, T0));
         }
      }
      emit_li(&p, T7, t->base);
      /* The victims' stores leave the write buffer. The train's own line
       * fills are in both states and cancel. */
      for (i = 0; i < 8; ++i)
         emit(&p, 0x0000001Eu /* ddiv zero, zero */);
      while ((CODE + 4 * p.count) & 31)
         emit(&p, mips_nop());
      for (i = 0; pass && i < TRAIN_ACCESSES; ++i)
         emit(&p, t->op + i * t->step);
      emit_stop(&p);
      if (!run_cold(&p, pass ? &with : &without))
         return -1;
   }
   return (long long)cpu_timing_window_pclock(&with) - (long long)cpu_timing_window_pclock(&without);
}

static void expect_between(const char *name, long long got, long long low, long long high)
{
   const int ok = got >= low && got <= high;

   printf("%s %s: %lld, console %lld to %lld\n", ok ? "ok  " : "FAIL", name, got, low, high);
   failures += !ok;
}

static void test_access_trains(void)
{
   const struct train lw_lines = { mips_lw(T1, 0, T7), 16, DATA };
   const struct train lw_cached = { mips_lw(T1, 0, T7), 4, DATA }, lw_uncached = { mips_lw(T1, 0, T7), 4, UNCACHED };
   const struct train sw_cached = { mips_sw(T1, 0, T7), 4, DATA }, sw_uncached = { mips_sw(T1, 0, T7), 4, UNCACHED };

   /* #912, #924 and #930; the ROM's bounds are in Count, half these. */
   expect_between("64 load misses: dirty victims over clean ones",
                  run_train(&lw_lines, LINES_DIRTY_VICTIM) - run_train(&lw_lines, LINES_CLEAN_VICTIM), 2030, 2128);
   expect_between("64 LW: kseg1 over cached",
                  run_train(&lw_uncached, LINES_HIT) - run_train(&lw_cached, LINES_HIT), 1950, 2020);
   expect_between("64 SW: kseg1 over cached",
                  run_train(&sw_uncached, LINES_HIT) - run_train(&sw_cached, LINES_HIT), 832, 888);
}

/* The instruction cache: 16 KiB direct mapped, 32-byte lines. A routine
 * called in a loop costs fills only on the first call, unless it sits 16 KiB
 * from the loop's line, where the two evict each other on every call. */
static void test_instruction_cache(void)
{
   static const uint32_t routine[] = { 0x03E00008u /* jr ra */, 0 };
   const unsigned calls = 50;
   long long misses[2] = { -1, -1 };
   int far;

   for (far = 0; far < 2; ++far)
   {
      struct mips_program p;
      struct cpu_timing_window w;
      size_t loop;
      uint32_t target;

      p.count = 0;
      emit(&p, mips_ori(T2, R0, (uint16_t)calls));
      while ((CODE + 4 * p.count) & 31)       /* the loop starts a cache line */
         emit(&p, mips_nop());
      loop = p.count;
      target = CODE + 4 * (uint32_t)loop + (far ? 0x4000u : 0x4020u);
      emit_li(&p, T9, 0x80000000u | target);
      emit(&p, mips_jalr(RA, T9));
      emit(&p, mips_addiu(T2, T2, -1));
      emit(&p, mips_bne(T2, R0, (int16_t)((int)loop - (int)p.count - 1)));
      emit(&p, mips_nop());
      emit_stop(&p);
      cpu_harness_load(target, routine, N(routine));
      if (run_cold(&p, &w))
         misses[far] = (long long)w.event[CT_E_ICACHE_MISS];
   }
   /* Three lines run: the prologue's, the loop's and the routine's. Aliased,
    * every call refills the routine's line and every return the loop's; the
    * first call's fill of the routine is the cold one counted above. */
   report("routine on another cache line: no fills after the first call",
          misses[0] == 3, misses[0], 3);
   report("routine 16 KiB away: two fills per call",
          misses[1] - misses[0] == 2 * (long long)calls - 1, misses[1] - misses[0],
          2 * (long long)calls - 1);
}

static void test_cache_instruction(void)
{
   /* Index_Write_Back_Invalidate (D) on a dirty line queues its write-back
    * and invalidates it: the next load misses and waits for the bus. */
   static const uint32_t dirty[] = { 0xAC600000u /* sw zero, 0(v1) */ };
   static const uint32_t flush_load[] = { 0xBC610000u /* cache 1, 0(v1) */, 0x8C600000u };
   /* Hit_Invalidate (I) on the line being executed: the next fetch refills. */
   const uint32_t invalidate_code[] = { 0xBF300000u /* cache 0x10, 0(t9) */, 0, 0 };
   struct mips_program p;
   struct cpu_timing_window with, without;
   struct run r;
   int with_op;

   if (measure(dirty, N(dirty), flush_load, N(flush_load), &r))
      report("CACHE write-back-invalidate, then a load of the line",
             event_delta(&r, CT_E_CACHE_OP_WRITEBACK) == 1
             && event_delta(&r, CT_E_DCACHE_LOAD_MISS) == 1
             && bucket_delta(&r, CT_B_CACHE_OP) == 5
             && bucket_delta(&r, CT_B_DCACHE_FILL) == 40
             && bucket_delta(&r, CT_B_WRITE_BUFFER) == 33,
             bucket_delta(&r, CT_B_WRITE_BUFFER), 33);

   for (with_op = 0; with_op < 2; ++with_op)
   {
      size_t i;
      p.count = 0;
      while ((CODE + 4 * p.count) & 31 || p.count < 8)
         emit(&p, mips_nop());
      emit_li(&p, T9, 0x80000000u | (CODE + 4 * (uint32_t)p.count));   /* this line */
      for (i = 0; i < N(invalidate_code); ++i)
         emit(&p, with_op ? invalidate_code[i] : mips_nop());
      emit_stop(&p);
      if (!run_cold(&p, with_op ? &with : &without))
      {
         report("CACHE hit-invalidate of the running line", 0, -1, 1);
         return;
      }
   }
   report("CACHE hit-invalidate of the running line refills it",
          with.event[CT_E_ICACHE_MISS] == without.event[CT_E_ICACHE_MISS] + 1
          && cpu_timing_window_pclock(&with) == cpu_timing_window_pclock(&without) + 5 + 48,
          (long long)with.event[CT_E_ICACHE_MISS] - (long long)without.event[CT_E_ICACHE_MISS], 1);
}

/* Code outside kseg0: the boot stub's four words run from kseg1 (SP DMEM),
 * one bus read each; a TLB-mapped routine goes through the two-entry
 * micro-TLB ([manual] 4.6.2: three cycles to refill it) and the cache. */
static void test_fetch_segments(void)
{
   static const uint32_t routine[] = { 0x03E00008u /* jr ra */, 0 };
   const uint32_t frame = 0x00010000u, va = 0x0DEA0000u;
   struct mips_program p;
   struct cpu_timing_window w;

   p.count = 0;
   emit(&p, mips_nop());
   emit_li(&p, T0, va);
   emit(&p, mips_mtc0(T0, 10));
   emit_li(&p, T0, ((frame >> 12) << 6) | 0x1F);
   emit(&p, mips_mtc0(T0, 2));
   emit(&p, mips_ori(T0, R0, 1));
   emit(&p, mips_mtc0(T0, 3));
   emit(&p, mips_mtc0(R0, 5));
   emit(&p, mips_mtc0(R0, 0));
   emit(&p, mips_tlbwi());
   emit_li(&p, S1, va);
   emit(&p, mips_jalr(RA, S1));
   emit(&p, mips_nop());
   emit(&p, mips_jalr(RA, S1));
   emit(&p, mips_nop());
   emit_stop(&p);
   cpu_harness_load(frame, routine, N(routine));
   if (!run_cold(&p, &w))
   {
      report("mapped and uncached fetches", 0, -1, 0);
      return;
   }
   report("boot stub: four uncached fetches from SP memory",
          w.event[CT_E_UNCACHED_FETCH] == 4 && w.bucket[CT_B_UNCACHED_FETCH] == 4 * 21,
          (long long)w.bucket[CT_B_UNCACHED_FETCH], 4 * 21);
   report("mapped routine called twice: one micro-TLB refill",
          w.event[CT_E_ITLB_MISS] == 1 && w.bucket[CT_B_ITLB] == 3,
          (long long)w.bucket[CT_B_ITLB], 3);
}

/* Every cycle is booked once: the buckets add up to the classes plus the
 * fetch-side, nullified-slot and exception buckets. */
static void test_accounting(void)
{
   static const uint32_t body[] = { 0x8C602000u, 0x00000018u, 0xA2000000u, 0x8E000000u };
   struct cpu_timing_window w;
   uint64_t classes = 0, instructions = 0;
   int i;

   if (!run_program(warm, N(warm), body, N(body), 1, &w))
   {
      report("bucket and class totals agree", 0, -1, 0);
      return;
   }
   for (i = 0; i < CT_C_COUNT; ++i)
   {
      classes += w.class_pclock[i];
      instructions += w.class_instructions[i];
   }
   classes += w.bucket[CT_B_NULLIFIED] + w.bucket[CT_B_ICACHE_FILL] + w.bucket[CT_B_ITLB]
            + w.bucket[CT_B_UNCACHED_FETCH] + w.bucket[CT_B_EXCEPTION];
   /* A fetch that waits for the write buffer books the wait outside the
    * instruction; this program has none. */
   report("bucket and class totals agree",
          classes == cpu_timing_window_pclock(&w) && instructions == w.instructions
          && w.bucket[CT_B_BASE] == w.instructions,
          (long long)classes, (long long)cpu_timing_window_pclock(&w));
}

int main(void)
{
   setvbuf(stdout, NULL, _IONBF, 0);
   test_memory();
   test_interlocks();
   test_multi_cycle();
   test_branches_and_exceptions();
   test_data_cache_size();
   test_access_trains();
   test_instruction_cache();
   test_cache_instruction();
   test_fetch_segments();
   test_accounting();
   return failures ? 1 : 0;
}
