/* The yield-loop idle skip (r4300/idle_yield.h) is exact: a synthetic idle
 * thread spinning in `for (;;) yield();` gives the same machine with the skip
 * on as with it off (PARALLEL_N64_IDLE_YIELD=0), on every engine.
 *
 * yield() is shaped like libultra's osYieldThread: it saves registers to a
 * thread record and a stack frame, links and unlinks the record, disables
 * and restores interrupts through Status, reads MI_INTR_MASK and writes it
 * back unchanged, and runs a short counted loop with interrupts on. COP0 Compare interrupts at a
 * period that is no multiple of the turn, so they land at different points
 * of it; the handler records Count, EPC and Cause, moves Compare on and
 * returns, and the sixth stops the run. VI events (no CPU interrupt) fall in
 * between and end skips too. The two runs must agree on those records, on
 * every GPR and Count at the stop, and on the thread record and stack.
 *
 * The skip must also take place where it applies (the pure interpreter, the
 * block JIT, the x86-64 recompiler), and nowhere else: not on the cached
 * interpreter, and not when a turn changes memory or reads Count. The
 * per-session count of loop entries must be the same with the skip on and
 * off, and nonzero wherever the loop is recognised; the count of skipped
 * turns zero with it off. Each case
 * runs in kseg0 and through a TLB mapping (Indiana Jones runs its idle loop
 * at 0x40000000), at CountPerOp 1 to 3. yield() is on another page than the
 * loop, as osYieldThread is, so a turn leaves the loop's block and comes back
 * to it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "r4300/idle_yield.h"
#include "r4300/r4300.h"

#define EVENTS 6
#define FIRST_EVENT 50000u
#define PERIOD 300007u

#define CODE_PHYS 0x40000u   /* the loop, at +0x100 */
#define DATA_PHYS 0x41000u   /* thread record */
#define YIELD_PHYS 0x42000u  /* yield(), at +0x200 */
#define STACK_TOP 0x80030000u
#define RECORDS 0x80010000u  /* event count, then Count, EPC, Cause per event */

enum variant { IDLE, BUSY, READS_COUNT };

struct outcome
{
   uint32_t records[4 + 4 * EVENTS];
   uint64_t gpr[32];
   uint32_t count;
   uint32_t data[64];
   uint32_t stack[64];
   struct idle_yield_stats stats;
};

static unsigned cpo;

static void prepare(void)
{
   count_per_op = cpo;
}

static uint32_t mips_and(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x24); }
static uint32_t mips_lbu(unsigned rt, int16_t off, unsigned base) { return mips_i(0x24, base, rt, (uint16_t)off); }
static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }
static uint32_t mips_sll(unsigned rd, unsigned rt, unsigned sa) { return mips_r(0, rt, rd, sa, 0x00); }

/* The idle thread's loop at virtual `code` (physical CODE_PHYS) and yield()
 * at virtual `yield` (YIELD_PHYS), with the thread record at virtual `data`. */
static void load_thread(uint32_t code, uint32_t yield, uint32_t data, enum variant v)
{
   struct mips_program loop, y;
   size_t back;

   loop.count = 0;
   emit(&loop, mips_jal(yield + 0x200));
   emit(&loop, mips_nop());
   emit(&loop, mips_j(code + 0x100));
   emit(&loop, mips_nop());
   cpu_harness_load(CODE_PHYS + 0x100, loop.words, loop.count);

   y.count = 0;
   emit(&y, mips_addiu(SP, SP, -32));
   emit(&y, mips_sw(RA, 28, SP));
   emit(&y, mips_sw(S0, 24, SP));
   emit_li(&y, S1, data);
   /* Interrupts off, as __osDisableInt. */
   emit(&y, mips_mfc0(T0, 12));
   emit(&y, mips_addiu(AT, R0, -2));
   emit(&y, mips_and(T1, T0, AT));
   emit(&y, mips_mtc0(T1, 12));
   /* The context save. */
   emit(&y, mips_sd(S0, 0, S1));
   emit(&y, mips_sd(SP, 8, S1));
   emit(&y, mips_sd(RA, 16, S1));
   emit(&y, mips_sw(T0, 24, S1));
   /* Into the run queue and out again. */
   emit(&y, mips_lw(T2, 32, S1));
   emit(&y, mips_sw(S1, 32, S1));
   emit(&y, mips_sw(T2, 32, S1));
   emit(&y, mips_lbu(T5, 40, S1));
   emit(&y, mips_sb(T5, 40, S1));
   emit(&y, mips_sh(R0, 42, S1));
   /* The RCP interrupt mask, written back unchanged (0 sets and clears
    * nothing). */
   emit(&y, mips_lui(T3, 0xA430));
   emit(&y, mips_lw(T4, 0x000C, T3));
   emit(&y, mips_sw(R0, 0x000C, T3));
   if (v == BUSY)
   {
      /* A counter the turn moves on: no turn repeats the last. */
      emit(&y, mips_lw(T7, 48, S1));
      emit(&y, mips_addiu(T7, T7, 1));
      emit(&y, mips_sw(T7, 48, S1));
   }
   if (v == READS_COUNT)
      emit(&y, mips_mfc0(T7, 9));
   /* Interrupts back on, as __osRestoreInt: a Compare interrupt that came
    * due while they were off is taken here. */
   emit(&y, mips_mtc0(T0, 12));
   /* A short counted loop, with interrupts on: one that comes due here is
    * taken at a branch. */
   emit(&y, mips_addiu(T6, R0, 5));
   back = emit(&y, mips_addiu(T6, T6, -1));
   emit(&y, mips_bne(T6, R0, (int16_t)((int)back - (int)y.count - 1)));
   emit(&y, mips_nop());
   emit(&y, mips_lw(S0, 24, SP));
   emit(&y, mips_lw(RA, 28, SP));
   emit(&y, mips_jr(RA));
   emit(&y, mips_addiu(SP, SP, 32));
   cpu_harness_load(YIELD_PHYS + 0x200, y.words, y.count);
}

/* The general exception vector: record the event, move Compare on, return;
 * the EVENTS-th event stops the run. Only k0 and k1 are used. */
static void load_handler(void)
{
   struct mips_program h;
   size_t branch;

   h.count = 0;
   emit(&h, mips_lui(K1, RECORDS >> 16));
   emit(&h, mips_lw(K0, 0, K1));
   emit(&h, mips_addiu(K0, K0, 1));
   emit(&h, mips_sw(K0, 0, K1));
   emit(&h, mips_sll(K0, K0, 4));
   emit(&h, mips_addu(K1, K1, K0));
   emit(&h, mips_mfc0(K0, 9));
   emit(&h, mips_sw(K0, 0, K1));
   emit(&h, mips_mfc0(K0, 14));
   emit(&h, mips_sw(K0, 4, K1));
   emit(&h, mips_mfc0(K0, 13));
   emit(&h, mips_sw(K0, 8, K1));
   emit(&h, mips_lui(K1, RECORDS >> 16));
   emit(&h, mips_lw(K0, 0, K1));
   emit(&h, mips_addiu(K0, K0, -EVENTS));
   branch = emit(&h, mips_bne(K0, R0, 0));
   emit(&h, mips_nop());
   emit_stop(&h);
   h.words[branch] = mips_bne(K0, R0, (int16_t)((int)h.count - (int)branch - 1));
   emit(&h, mips_mfc0(K0, 11));
   emit_li(&h, K1, PERIOD);
   emit(&h, mips_addu(K0, K0, K1));
   emit(&h, mips_mtc0(K0, 11));
   emit(&h, mips_eret());
   cpu_harness_load(0x180, h.words, h.count);
}

static int run(enum cpu_engine engine, int mapped, enum variant v, int skip, struct outcome *out)
{
   const uint32_t code = mapped ? 0x40000000u : 0x80000000u | CODE_PHYS;
   const uint32_t yield = mapped ? 0x40001000u : 0x80000000u | YIELD_PHYS;
   const uint32_t data = mapped ? 0x40002000u : 0x80000000u | DATA_PHYS;
   struct mips_program p;
   unsigned i;

   if (skip)
      unsetenv("PARALLEL_N64_IDLE_YIELD");
   else
      setenv("PARALLEL_N64_IDLE_YIELD", "0", 1);

   load_thread(code, yield, data, v);
   load_handler();

   p.count = 0;
   if (mapped)
   {
      /* Two TLB entries, cached, dirty, valid, global: 0x40000000 ->
       * CODE_PHYS and 0x40001000 -> YIELD_PHYS; 0x40002000 -> DATA_PHYS
       * (its odd page invalid). */
      emit(&p, mips_mtc0(R0, 0));
      emit(&p, mips_mtc0(R0, 5));
      emit_li(&p, T0, 0x40000000u);
      emit(&p, mips_mtc0(T0, 10));
      emit_li(&p, T0, ((CODE_PHYS >> 12) << 6) | 0x1F);
      emit(&p, mips_mtc0(T0, 2));
      emit_li(&p, T0, ((YIELD_PHYS >> 12) << 6) | 0x1F);
      emit(&p, mips_mtc0(T0, 3));
      emit(&p, mips_tlbwi());
      emit_li(&p, T0, 1);
      emit(&p, mips_mtc0(T0, 0));
      emit_li(&p, T0, 0x40002000u);
      emit(&p, mips_mtc0(T0, 10));
      emit_li(&p, T0, ((DATA_PHYS >> 12) << 6) | 0x1F);
      emit(&p, mips_mtc0(T0, 2));
      emit_li(&p, T0, 0x01);
      emit(&p, mips_mtc0(T0, 3));
      emit(&p, mips_tlbwi());
   }
   emit_li(&p, SP, STACK_TOP);
   emit_li(&p, S0, 0x12345678u);
   emit(&p, mips_mfc0(T0, 9));
   emit_li(&p, T1, FIRST_EVENT);
   emit(&p, mips_addu(T0, T0, T1));
   emit(&p, mips_mtc0(T0, 11));
   emit_li(&p, T1, 0x8001u);           /* IM7 and IE; EXL, ERL, BEV clear */
   emit(&p, mips_mtc0(T1, 12));
   emit_li(&p, T0, code + 0x100);
   emit(&p, mips_jr(T0));
   emit(&p, mips_nop());

   cpu_harness_set_prepare_hook(prepare);
   if (cpu_harness_run(engine, p.words, p.count, 0x1000) != 1)
      return 0;

   memset(out, 0, sizeof(*out));
   for (i = 0; i < sizeof(out->records) / 4; ++i)
      out->records[i] = cpu_harness_read_word((RECORDS & 0x7FFFFF) + 4 * i);
   for (i = 0; i < 32; ++i)
      out->gpr[i] = cpu_harness_gpr(i);
   out->count = cpu_harness_cp0(9);
   for (i = 0; i < 64; ++i)
   {
      out->data[i] = cpu_harness_read_word(DATA_PHYS + 4 * i);
      out->stack[i] = cpu_harness_read_word((STACK_TOP & 0x7FFFFF) - 256 + 4 * i);
   }
   out->stats = idle_yield_stats;
   return out->records[0] == EVENTS;
}

static int same_machine(const struct outcome *a, const struct outcome *b)
{
   return !memcmp(a->records, b->records, sizeof(a->records))
       && !memcmp(a->gpr, b->gpr, sizeof(a->gpr))
       && a->count == b->count
       && !memcmp(a->data, b->data, sizeof(a->data))
       && !memcmp(a->stack, b->stack, sizeof(a->stack));
}

/* The event times differ between events: the Compare period is no multiple
 * of the turn, so the interrupts land at different points of it. */
static int epcs_vary(const struct outcome *o)
{
   unsigned i;
   for (i = 2; i <= EVENTS; ++i)
      if (o->records[4 * i + 1] != o->records[5])
         return 1;
   return 0;
}

static int form_cases(void)
{
   const uint32_t at = 0x80040108u;
   const uint32_t jal = mips_jal(0x80040200u), j = mips_j(0x80040100u);
   int failures = 0;

#define EXPECT(cond, what) do { if (!(cond)) { printf("FAIL form: %s\n", what); ++failures; } } while (0)
   EXPECT(idle_yield_form(at, j, 0, jal, 0), "the loop");
   EXPECT(!idle_yield_form(at, j, 1, jal, 0), "a J slot that is not a NOP");
   EXPECT(!idle_yield_form(at, j, 0, jal, 1), "a JAL slot that is not a NOP");
   EXPECT(!idle_yield_form(at, mips_j(0x80040104u), 0, jal, 0), "a J to elsewhere");
   EXPECT(!idle_yield_form(at, j, 0, mips_j(0x80040200u), 0), "a head that is not a JAL");
   EXPECT(!idle_yield_form(at, j, 0, mips_jal(0x80040104u), 0), "a call into the loop");
   EXPECT(!idle_yield_form(0x80041004u, mips_j(0x80040FFCu), 0, jal, 0), "a head on the page before");
   EXPECT(!idle_yield_form(0x80040FFCu, mips_j(0x80040FF4u), 0, jal, 0), "a slot on the next page");
   EXPECT(idle_yield_form(0x40036DA8u, 0x0800DB68u, 0, 0x0C0112ECu, 0), "Indiana Jones's loop");
#undef EXPECT
   printf("%s idle_yield_form\n", failures ? "FAIL" : "ok  ");
   return failures;
}

int main(void)
{
   static const enum cpu_engine engines[] = { ENGINE_PURE, ENGINE_BLOCK_JIT, ENGINE_DYNAREC, ENGINE_CACHED };
   static const char *const variants[] = { "idle", "busy", "reads-count" };
   int failures = form_cases();
   unsigned e, mapped, v;

   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = 0; e < sizeof(engines) / sizeof(engines[0]); ++e)
      for (cpo = 1; cpo <= 3; ++cpo)
         for (mapped = 0; mapped < 2; ++mapped)
            for (v = IDLE; v <= READS_COUNT; ++v)
            {
               static struct outcome off, on;
               int expect_skip = v == IDLE && engines[e] != ENGINE_CACHED;
               int ok;
#ifndef DYNAREC
               /* The harness runs the cached interpreter in its place. */
               if (engines[e] == ENGINE_DYNAREC)
                  expect_skip = 0;
#endif
               /* Every RDRAM access through the RDRAM guard's wrappers,
                * which the trace does not accept (the core installs them
                * only with the RSP time slice, which the probe declines). */
               if (cpu_harness_all_guarded())
                  expect_skip = 0;
               ok = run(engines[e], (int)mapped, (enum variant)v, 0, &off)
                  && run(engines[e], (int)mapped, (enum variant)v, 1, &on);
               ok = ok && same_machine(&off, &on) && off.stats.skips == 0 && off.stats.turns == 0
                  && off.stats.entries == on.stats.entries
                  && (!expect_skip || off.stats.entries > 0)
                  && (expect_skip ? on.stats.skips > 0 && on.stats.turns > 1000
                                  : on.stats.skips == 0);
               ok = ok && epcs_vary(&on);
               printf("%s %s cpo=%u %s %s: entered %llu loops (off %llu), traced %llu, qualified %llu, "
                      "skips %llu over %llu turns, Count at stop %08x\n",
                     ok ? "ok  " : "FAIL", cpu_engine_names[engines[e]], cpo,
                     mapped ? "mapped" : "kseg0", variants[v],
                     (unsigned long long)on.stats.entries, (unsigned long long)off.stats.entries,
                     (unsigned long long)on.stats.probes, (unsigned long long)on.stats.qualified,
                     (unsigned long long)on.stats.skips, (unsigned long long)on.stats.turns, on.count);
               failures += !ok;
            }
   unsetenv("PARALLEL_N64_IDLE_YIELD");
   return failures ? 1 : 0;
}
