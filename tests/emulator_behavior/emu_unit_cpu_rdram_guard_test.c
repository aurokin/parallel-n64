/* Every RDRAM writer the CPU can drive is ordered against marked RDP input
 * (ri/rdram_guard.h) on all three engines: the pure and cached interpreters
 * and the x86-64 recompiler, whose inline stores test rdram_guard_fast_tag
 * and rdram_guard_page. A store to CPU_HARNESS_HOOK marks a span, as the
 * renderer does when it accepts a command. The drain callback records the
 * watched word, which must still hold its old value: the write waits for the
 * drain. Stores that do not change marked bytes, and stores with nothing
 * marked, must not drain. CPU-started SP DMA, SI DMA and PI DMA are checked
 * the same way. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "ri/rdram_guard.h"

#define CODE 0x00001000u
#define DATA 0x00110000u

static int failures;
static unsigned drains;
static uint32_t watch, seen;
static uint32_t mark_address, mark_length;

static void drain(void)
{
   ++drains;
   seen = cpu_harness_read_word(watch);
}

static void mark(void)
{
   rdram_guard_mark(mark_address, mark_length);
}

struct expect
{
   unsigned drains;
   uint32_t seen;   /* watched word at the drain */
   uint32_t final;  /* watched word afterwards; ANY_NONZERO for DMA from the cartridge */
};

#define ANY_NONZERO 0xffffffffu

static void check(enum cpu_engine e, const char *name, const struct mips_program *p,
      uint32_t span_address, uint32_t span_length, uint32_t watched, struct expect want)
{
   int ran, ok;
   drains = 0;
   seen = 0x5a5a5a5au;
   watch = watched;
   mark_address = span_address;
   mark_length = span_length;
   ran = cpu_harness_run(e, p->words, p->count, CODE);
   ok = ran && drains == want.drains && (!want.drains || seen == want.seen)
      && (want.final == ANY_NONZERO ? cpu_harness_read_word(watched) != 0
                                    : cpu_harness_read_word(watched) == want.final);
   printf("%s %-18s %s: drains=%u seen=0x%08x final=0x%08x\n", ok ? "ok  " : "FAIL",
         cpu_engine_names[e], name, drains, seen, cpu_harness_read_word(watched));
   failures += !ok;
   /* A mark no write needed stays outstanding; the renderer would retire it. */
   rdram_guard_retire();
}

/* Program prologue: s1 = kseg0 DATA, s2 = kseg1 DATA, t2 and t3 = values to
 * store, then (when `marked`) the hook store that marks the span. */
static void begin(struct mips_program *p, int marked)
{
   p->count = 0;
   emit(p, mips_nop());
   emit_li(p, S1, 0x80000000u | DATA);
   emit_li(p, S2, 0xA0000000u | DATA);
   emit_li(p, T2, 0xcafef00du);
   emit_li(p, T3, 0x00000000u);
   if (marked)
   {
      emit(p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
      emit(p, mips_sw(R0, 0, K1));
   }
}

int main(void)
{
   struct mips_program p;
   enum cpu_engine e;
   const struct expect waits = { 1, 0, 0xcafef00du };
   const struct expect waits_byte = { 1, 0, 0x0d000000u };
   const struct expect waits_half = { 1, 0, 0x0000f00du };
   const struct expect none_zero = { 0, 0, 0 };
   const struct expect none_store = { 0, 0, 0xcafef00du };

   setvbuf(stdout, NULL, _IONBF, 0);
   rdram_guard_set_enabled(1);
   rdram_guard_set_drain(drain);
   cpu_harness_set_hook(mark);

   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e)
   {
      begin(&p, 1);
      emit(&p, mips_sw(T2, 0, S1));
      emit_stop(&p);
      check(e, "SW into a marked doubleword", &p, DATA, 8, DATA, waits);

      begin(&p, 1);
      emit(&p, mips_sw(T2, 0, S2));
      emit_stop(&p);
      check(e, "SW through kseg1", &p, DATA, 8, DATA, waits);

      begin(&p, 1);
      emit(&p, mips_sb(T2, 0, S1));
      emit_stop(&p);
      check(e, "SB into a mark", &p, DATA, 8, DATA, waits_byte);

      begin(&p, 1);
      emit(&p, mips_sh(T2, 2, S1));
      emit_stop(&p);
      check(e, "SH into a mark", &p, DATA, 8, DATA, waits_half);

      begin(&p, 1);
      emit(&p, mips_dadd(T4, T2, R0));
      emit(&p, mips_sd(T4, 0, S1));
      emit_stop(&p);
      check(e, "SD into a mark", &p, DATA + 4, 4, DATA + 4, waits);

      begin(&p, 1);
      emit(&p, mips_swl(T2, 0, S1));
      emit_stop(&p);
      check(e, "SWL into a mark", &p, DATA, 8, DATA, waits);

      begin(&p, 1);
      emit(&p, mips_sw(T3, 0, S1));
      emit_stop(&p);
      check(e, "SW of the same bytes", &p, DATA, 8, DATA, none_zero);

      begin(&p, 1);
      emit(&p, mips_sw(T2, 8, S1));
      emit_stop(&p);
      check(e, "SW beside the mark", &p, DATA, 8, DATA + 8, none_store);

      begin(&p, 1);
      emit(&p, mips_sw(T2, 0x1000, S1));
      emit_stop(&p);
      check(e, "SW to another page", &p, DATA, 8, DATA + 0x1000, none_store);

      begin(&p, 0);
      emit(&p, mips_sw(T2, 0, S1));
      emit_stop(&p);
      check(e, "SW with nothing marked", &p, DATA, 8, DATA, none_store);

      /* The first store drains and retires; the second runs unguarded. */
      begin(&p, 1);
      emit(&p, mips_sw(T2, 0, S1));
      emit(&p, mips_sw(T3, 0, S1));
      emit(&p, mips_sw(T2, 0, S1));
      emit_stop(&p);
      check(e, "SW again after the drain", &p, DATA, 8, DATA, waits);

      /* CPU-started SP DMA, 8 bytes of DMEM to RDRAM. */
      begin(&p, 1);
      emit_li(&p, T0, 0xA4000000u);
      emit(&p, mips_sw(T2, 0, T0));
      emit_li(&p, T0, 0xA4040000u);
      emit(&p, mips_sw(R0, 0, T0));
      emit_li(&p, T4, DATA);
      emit(&p, mips_sw(T4, 4, T0));
      emit_li(&p, T4, 7);
      emit(&p, mips_sw(T4, 0xC, T0));
      emit_stop(&p);
      check(e, "SP DMA into a mark", &p, DATA, 8, DATA, waits);

      /* SI DMA, 64 bytes of PIF RAM (all zero) to RDRAM over a written word. */
      begin(&p, 0);
      emit(&p, mips_sw(T2, 0x20, S1));
      emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
      emit(&p, mips_sw(R0, 0, K1));
      emit_li(&p, T0, 0xA4800000u);
      emit_li(&p, T4, DATA);
      emit(&p, mips_sw(T4, 0, T0));
      emit_li(&p, T4, 0x1FC007C0u);
      emit(&p, mips_sw(T4, 4, T0));
      emit_stop(&p);
      {
         const struct expect si = { 1, 0xcafef00du, 0 };
         check(e, "SI DMA into a mark", &p, DATA + 0x20, 8, DATA + 0x20, si);
      }

      /* PI DMA from the cartridge, which the harness reads as zeros, over a
       * written word inside the mark, and over one beside it. */
      begin(&p, 0);
      emit(&p, mips_sw(T2, 0, S1));
      emit(&p, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
      emit(&p, mips_sw(R0, 0, K1));
      emit_li(&p, T0, 0xA4600000u);
      emit_li(&p, T4, DATA);
      emit(&p, mips_sw(T4, 0, T0));
      emit_li(&p, T4, 0x10000000u);
      emit(&p, mips_sw(T4, 4, T0));
      emit_li(&p, T4, 7);
      emit(&p, mips_sw(T4, 0xC, T0));
      emit_stop(&p);
      {
         const struct expect pi = { 1, 0xcafef00du, 0 };
         check(e, "PI DMA into a mark", &p, DATA, 8, DATA, pi);
      }
      {
         struct mips_program q;
         begin(&q, 0);
         emit(&q, mips_sw(T2, 0x100, S1));
         emit(&q, mips_lui(K1, CPU_HARNESS_HOOK >> 16));
         emit(&q, mips_sw(R0, 0, K1));
         emit_li(&q, T0, 0xA4600000u);
         emit_li(&q, T4, DATA + 0x100);
         emit(&q, mips_sw(T4, 0, T0));
         emit_li(&q, T4, 0x10000000u);
         emit(&q, mips_sw(T4, 4, T0));
         emit_li(&q, T4, 7);
         emit(&q, mips_sw(T4, 0xC, T0));
         emit_stop(&q);
         {
            const struct expect beside = { 0, 0, 0 };
            check(e, "PI DMA beside a mark", &q, DATA, 8, DATA + 0x100, beside);
         }
      }
   }
   return failures ? 1 : 0;
}
