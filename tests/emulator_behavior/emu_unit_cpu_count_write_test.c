/* A write to Count changes Count and nothing else (ares: the MTC0 Count case
 * only sets the register; VI, AI, PI, SI, RSP and RDP run on their own
 * clocks). So an event scheduled before the write fires the same number of
 * instructions later whether or not Count was written, and the Compare
 * interrupt fires when the new Count reaches Compare.
 *
 * Each program schedules something, optionally writes Count, then polls in a
 * loop of fixed length until the event shows (MI_INTR_REG.PI for a PI DMA
 * end, Cause.IP7 for Compare; interrupts stay disabled) and records the loop
 * passes (s0), Count just before the write (s1), the value written (t5) and
 * Count when the event was seen (t2).
 *
 * PI cases: a cart-to-RDRAM DMA of 0x800 bytes, whose end is 256 Count away
 * (length / 8); then Count is written backwards, to 0 (as IPL3 does), forwards
 * by less and by more than that distance, to values that wrap through zero
 * after and before the event, and half the Count range away. Each must see
 * the event after exactly as many loop passes as the run without a write.
 *
 * VI cases: after a VI, Count is written; the next VI and the one after it
 * must come after as many loop passes as without the write (VI is clocked
 * by its own clock), and VI_CURRENT read right after the write must be the
 * same line.
 *
 * Compare cases: Compare is set (relative to Count, or absolute), then Count
 * is written. The interrupt must be seen within two loop passes of the new
 * Count reaching Compare, including across a wrap, or not at all when the
 * write jumps past Compare (the next match is a full wrap away). A write that
 * makes Count equal to Compare is not covered.
 *
 * Other writers: moving Compare later past a pending PI end while Compare is
 * the next event, and a PI reset that cancels the DMA end that is next, must
 * not leave the old time as the next interrupt check (which took the
 * following event early).
 *
 * The harness powers on with the first VI at Count 5,000 and Count at 0x5000;
 * a warm-up loop lets it be taken first.
 *
 * Savestate case (ADR-0019): a state saved right after a Count write, or
 * right before it, and loaded by a fresh-style process (decoded blocks
 * dropped) must continue as the saving run does. */
#include <stdio.h>
#include <string.h>

#include "support/cpu_harness.h"
#include "main/savestates.h"
#include "r4300/cached_interp.h"
#include "r4300/r4300_core.h"

#define CODE 0x00001000u
#define PI_BASE 0xA4600000u
#define MI_BASE 0xA4300000u
#define VI_BASE 0xA4400000u
#define LOOP_LIMIT 200000u
#define PASS_COUNTS 14u            /* 7 instructions x count_per_op 2 */

static uint32_t mips_andi(unsigned rt, unsigned rs, uint16_t imm) { return mips_i(0x0C, rs, rt, imm); }
static uint32_t mips_addu(unsigned rd, unsigned rs, unsigned rt) { return mips_r(rs, rt, rd, 0, 0x21); }

enum write_kind { NO_WRITE, WRITE_RELATIVE, WRITE_ABSOLUTE };
enum event_kind { EVENT_PI, EVENT_COMPARE };

struct result { int seen; uint64_t passes; uint32_t before, written, at_event, compare; };

/* Compare cases: compare_delta is added to Count, or is Compare itself. */
static int compare_absolute;

static int failures;

/* Hook support for the savestate case. */
enum hook_mode { HOOK_NONE, HOOK_SAVE, HOOK_LOAD };
static enum hook_mode hook_mode;
static unsigned char state[24u << 20];
static int hook_failures;

static void save_hook(void)
{
   size_t size = savestates_get_m64p_size();
   if (hook_mode == HOOK_NONE)
      return;
   if (size > sizeof(state) || !savestates_save_m64p(state, sizeof(state))) {
      hook_failures++;
      return;
   }
   if (hook_mode == HOOK_LOAD) {
      if (get_r4300_emumode() != 0) {
         free_blocks();
         init_blocks();
         savestates_load_set_pc(UINT32_C(0xa4000040));
      }
      if (!savestates_load_m64p(state, size))
         hook_failures++;
   }
}

/* hook_at: -1 none, 0 right before the Count write, 1 right after it. */
static struct result run(enum cpu_engine e, enum event_kind ev, enum write_kind w,
                         uint32_t value, uint32_t compare_delta, int hook_at)
{
   struct mips_program p;
   struct result r;
   size_t loop, done_branch;

   p.count = 0;
   /* Power-on leaves the first VI (Count 5,000) behind Count (0x5000); let the
    * first interrupt checks take it before anything is measured. */
   emit(&p, mips_ori(T0, R0, 200));
   emit(&p, mips_addiu(T0, T0, -1));
   emit(&p, mips_bne(T0, R0, -2));
   emit(&p, mips_nop());
   emit(&p, mips_lui(T4, PI_BASE >> 16));
   emit(&p, mips_lui(T6, MI_BASE >> 16));
   emit_li(&p, K0, CPU_HARNESS_HOOK);
   if (ev == EVENT_PI) {
      emit_li(&p, T0, 0x00100000);
      emit(&p, mips_sw(T0, 0x0, T4));          /* PI_DRAM_ADDR */
      emit_li(&p, T0, 0x10000000);
      emit(&p, mips_sw(T0, 0x4, T4));          /* PI_CART_ADDR */
      emit(&p, mips_ori(T0, R0, 0x7FF));
      emit(&p, mips_sw(T0, 0xC, T4));          /* PI_WR_LEN: the DMA starts */
   } else {
      if (compare_absolute) {
         emit_li(&p, T3, compare_delta);
      } else {
         emit(&p, mips_mfc0(T3, 9));
         emit_li(&p, T7, compare_delta);
         emit(&p, mips_addu(T3, T3, T7));      /* Compare = Count + delta */
      }
      emit(&p, mips_mtc0(T3, 11));
   }
   if (hook_at == 0)
      emit(&p, mips_sw(R0, 0, K0));
   else
      emit(&p, mips_nop());
   emit(&p, mips_mfc0(S1, 9));
   if (w == WRITE_ABSOLUTE) {
      emit_li(&p, T5, value);
   } else {
      emit_li(&p, T7, value);
      emit(&p, mips_addu(T5, S1, T7));
   }
   emit(&p, mips_mtc0(T5, w == NO_WRITE ? 14 : 9));   /* EPC instead keeps the length */
   if (hook_at == 1)
      emit(&p, mips_sw(R0, 0, K0));
   else
      emit(&p, mips_nop());
   loop = p.count;
   if (ev == EVENT_PI) {
      emit(&p, mips_lw(T1, 0x8, T6));          /* MI_INTR_REG */
      emit(&p, mips_andi(T1, T1, 0x10));       /* PI */
   } else {
      emit(&p, mips_mfc0(T1, 13));             /* Cause */
      emit(&p, mips_andi(T1, T1, 0x8000));     /* IP7 */
   }
   done_branch = emit(&p, mips_bne(T1, R0, 0));
   emit(&p, mips_nop());
   emit(&p, mips_addiu(S0, S0, 1));
   emit(&p, mips_bne(S0, S5, (int16_t)(loop - p.count - 1)));
   emit(&p, mips_nop());
   emit(&p, mips_beq(R0, R0, 2));              /* loop exhausted: s6 stays 0 */
   emit(&p, mips_nop());
   p.words[done_branch] = mips_bne(T1, R0, (int16_t)(p.count - done_branch - 1));
   emit(&p, mips_ori(S6, R0, 1));              /* event seen */
   emit(&p, mips_mfc0(T2, 9));
   emit_stop(&p);

   cpu_harness_set_gpr(S5, LOOP_LIMIT);
   memset(&r, 0, sizeof(r));
   if (!cpu_harness_run(e, p.words, p.count, CODE)) {
      printf("FAIL %-18s program did not stop\n", cpu_engine_names[e]);
      failures++;
      return r;
   }
   r.seen = cpu_harness_gpr(S6) == 1;
   r.passes = cpu_harness_gpr(S0);
   r.before = (uint32_t)cpu_harness_gpr(S1);
   r.written = (uint32_t)cpu_harness_gpr(T5);
   r.at_event = (uint32_t)cpu_harness_gpr(T2);
   r.compare = (uint32_t)cpu_harness_gpr(T3);
   return r;
}

/* Count elapsed from the write (or from just before the non-write) to the
 * moment the event was seen. */
static int64_t elapsed(const struct result *r, enum write_kind w)
{
   return (int64_t)(uint32_t)(r->at_event - (w == NO_WRITE ? r->before : r->written));
}

static void pi_case(enum cpu_engine e, const char *name, enum write_kind w, uint32_t value)
{
   struct result base = run(e, EVENT_PI, NO_WRITE, 0, 0, -1);
   struct result got = run(e, EVENT_PI, w, value, 0, -1);
   int ok = base.seen && got.seen && got.passes == base.passes;
   printf("%s %-18s PI DMA end, Count %-28s passes %6llu (no write %llu), "
          "Count from write to event %lld (no write %lld, %+lld)\n",
          ok ? "ok  " : "FAIL", cpu_engine_names[e], name,
          got.seen ? (unsigned long long)got.passes : 0ull, (unsigned long long)base.passes,
          got.seen ? (long long)elapsed(&got, w) : -1ll, (long long)elapsed(&base, NO_WRITE),
          got.seen ? (long long)(elapsed(&got, w) - elapsed(&base, NO_WRITE)) : 0ll);
   failures += !ok;
}

/* The interrupt must be seen within two loop passes of Count reaching
 * Compare, or not at all within the loop (about 2.8 million Count). */
static void compare_case(enum cpu_engine e, const char *name, enum write_kind w,
                         uint32_t value, uint32_t compare, int absolute, int expect_seen)
{
   struct result got;
   int ok;
   compare_absolute = absolute;
   got = run(e, EVENT_COMPARE, w, value, compare, -1);
   compare_absolute = 0;
   if (expect_seen)
      ok = got.seen && (uint32_t)(got.at_event - got.compare) < 2 * PASS_COUNTS;
   else
      ok = !got.seen;
   printf("%s %-18s Compare, %-38s %s at Count %08x (Compare %08x, written %08x, %+lld)\n",
          ok ? "ok  " : "FAIL", cpu_engine_names[e], name,
          got.seen ? "seen" : "not seen", got.at_event, got.compare, got.written,
          got.seen ? (long long)(int32_t)(got.at_event - got.compare) : 0ll);
   failures += !ok;
}

struct vi_result { int ok; uint64_t to_first, between; uint32_t line; };

/* Waits for a VI (MI_INTR_REG.VI, cleared through VI_CURRENT), optionally
 * writes Count, reads VI_CURRENT, then counts loop passes to the next VI
 * (s0) and from that one to the following VI (s4). */
static struct vi_result run_vi(enum cpu_engine e, enum write_kind w, uint32_t value)
{
   struct mips_program p;
   struct vi_result r;
   size_t wait, loop1, loop2, b1, b2;

   p.count = 0;
   emit(&p, mips_lui(T6, MI_BASE >> 16));
   emit(&p, mips_lui(T8, VI_BASE >> 16));
   wait = p.count;
   emit(&p, mips_lw(T1, 0x8, T6));
   emit(&p, mips_andi(T1, T1, 0x08));
   emit(&p, mips_beq(T1, R0, (int16_t)(wait - p.count - 1)));
   emit(&p, mips_nop());
   emit(&p, mips_sw(R0, 0x10, T8));            /* clear the VI interrupt */
   emit(&p, mips_mfc0(S1, 9));
   if (w == WRITE_ABSOLUTE) {
      emit_li(&p, T5, value);
   } else {
      emit_li(&p, T7, value);
      emit(&p, mips_addu(T5, S1, T7));
   }
   emit(&p, mips_mtc0(T5, w == NO_WRITE ? 14 : 9));
   emit(&p, mips_lw(S7, 0x10, T8));            /* VI_CURRENT right after */
   loop1 = p.count;
   emit(&p, mips_lw(T1, 0x8, T6));
   emit(&p, mips_andi(T1, T1, 0x08));
   b1 = emit(&p, mips_bne(T1, R0, 0));
   emit(&p, mips_nop());
   emit(&p, mips_addiu(S0, S0, 1));
   emit(&p, mips_bne(S0, S5, (int16_t)(loop1 - p.count - 1)));
   emit(&p, mips_nop());
   emit_stop(&p);
   p.words[b1] = mips_bne(T1, R0, (int16_t)(p.count - b1 - 1));
   emit(&p, mips_sw(R0, 0x10, T8));
   loop2 = p.count;
   emit(&p, mips_lw(T1, 0x8, T6));
   emit(&p, mips_andi(T1, T1, 0x08));
   b2 = emit(&p, mips_bne(T1, R0, 0));
   emit(&p, mips_nop());
   emit(&p, mips_addiu(S4, S4, 1));
   emit(&p, mips_bne(S4, S5, (int16_t)(loop2 - p.count - 1)));
   emit(&p, mips_nop());
   p.words[b2] = mips_bne(T1, R0, (int16_t)(p.count - b2 - 1));
   emit(&p, mips_ori(S6, R0, 1));
   emit_stop(&p);

   cpu_harness_set_gpr(S5, LOOP_LIMIT);
   memset(&r, 0, sizeof(r));
   r.ok = cpu_harness_run(e, p.words, p.count, CODE) && cpu_harness_gpr(S6) == 1;
   r.to_first = cpu_harness_gpr(S0);
   r.between = cpu_harness_gpr(S4);
   r.line = (uint32_t)cpu_harness_gpr(S7);
   return r;
}

static void vi_case(enum cpu_engine e, const char *name, enum write_kind w, uint32_t value)
{
   struct vi_result base = run_vi(e, NO_WRITE, 0);
   struct vi_result got = run_vi(e, w, value);
   int ok = base.ok && got.ok && got.to_first == base.to_first && got.between == base.between
      && got.line == base.line;
   printf("%s %-18s VI, Count %-26s passes to the next VI %llu (no write %llu), "
          "to the one after %llu (%llu), VI_CURRENT %u (%u)\n",
          ok ? "ok  " : "FAIL", cpu_engine_names[e], name,
          (unsigned long long)got.to_first, (unsigned long long)base.to_first,
          (unsigned long long)got.between, (unsigned long long)base.between, got.line, base.line);
   failures += !ok;
}

/* Other writers that drop the next event and so must refresh next_interrupt.
 *
 * Moving Compare: Compare = Count + 100 (the next event), a PI DMA end 256
 * Count away, then Compare moved to Count + 3000. The PI end must show after
 * as many loop passes as when the second write goes to EPC instead.
 *
 * Cancelling a PI DMA: Compare = Count + 3000, a PI DMA end 256 Count away
 * (now the next event), then a PI reset cancels it. Compare must be seen
 * within two loop passes of Count reaching it. */
enum dropped { MOVE_COMPARE_LATER, CANCEL_PI_DMA };

struct dropped_result { int ok, seen; uint64_t passes; uint32_t compare, seen_at; };

static struct dropped_result run_dropped(enum cpu_engine e, enum dropped how, int really)
{
   struct mips_program p;
   struct dropped_result r;
   size_t loop, b;

   p.count = 0;
   emit(&p, mips_ori(T0, R0, 200));             /* warm-up, as in run() */
   emit(&p, mips_addiu(T0, T0, -1));
   emit(&p, mips_bne(T0, R0, -2));
   emit(&p, mips_nop());
   emit(&p, mips_lui(T4, PI_BASE >> 16));
   emit(&p, mips_lui(T6, MI_BASE >> 16));
   emit(&p, mips_mfc0(T3, 9));
   emit(&p, mips_addiu(T3, T3, how == MOVE_COMPARE_LATER ? 100 : 3000));
   emit(&p, mips_mtc0(T3, 11));
   emit_li(&p, T0, 0x00100000);
   emit(&p, mips_sw(T0, 0x0, T4));
   emit_li(&p, T0, 0x10000000);
   emit(&p, mips_sw(T0, 0x4, T4));
   emit(&p, mips_ori(T0, R0, 0x7FF));
   emit(&p, mips_sw(T0, 0xC, T4));             /* PI end 256 Count away */
   if (how == MOVE_COMPARE_LATER) {
      emit(&p, mips_mfc0(T7, 9));
      emit(&p, mips_addiu(T7, T7, 3000));
      emit(&p, mips_mtc0(T7, really ? 11 : 14));
   } else {
      emit(&p, mips_ori(T0, R0, 0x1));
      emit(&p, mips_sw(T0, 0x10, T4));         /* PI_STATUS reset: cancelled */
   }
   loop = p.count;
   if (how == MOVE_COMPARE_LATER) {
      emit(&p, mips_lw(T1, 0x8, T6));          /* MI_INTR_REG.PI */
      emit(&p, mips_andi(T1, T1, 0x10));
   } else {
      emit(&p, mips_mfc0(T1, 13));             /* Cause.IP7 */
      emit(&p, mips_andi(T1, T1, 0x8000));
   }
   b = emit(&p, mips_bne(T1, R0, 0));
   emit(&p, mips_nop());
   emit(&p, mips_addiu(S0, S0, 1));
   emit(&p, mips_bne(S0, S5, (int16_t)(loop - p.count - 1)));
   emit(&p, mips_nop());
   emit(&p, mips_beq(R0, R0, 2));
   emit(&p, mips_nop());
   p.words[b] = mips_bne(T1, R0, (int16_t)(p.count - b - 1));
   emit(&p, mips_ori(S6, R0, 1));
   emit(&p, mips_mfc0(T2, 9));
   emit_stop(&p);

   cpu_harness_set_gpr(S5, LOOP_LIMIT);
   memset(&r, 0, sizeof(r));
   r.ok = cpu_harness_run(e, p.words, p.count, CODE);
   r.seen = cpu_harness_gpr(S6) == 1;
   r.passes = cpu_harness_gpr(S0);
   r.compare = (uint32_t)cpu_harness_gpr(T3);
   r.seen_at = (uint32_t)cpu_harness_gpr(T2);
   return r;
}

static void dropped_head_case(enum cpu_engine e, enum dropped how)
{
   struct dropped_result got = run_dropped(e, how, 1);
   int ok;
   if (how == MOVE_COMPARE_LATER) {
      struct dropped_result base = run_dropped(e, how, 0);
      ok = got.ok && base.ok && got.seen && base.seen && got.passes == base.passes;
      printf("%s %-18s Compare moved later past a pending PI end: PI end after %llu passes (%llu without the move)\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e],
             (unsigned long long)got.passes, (unsigned long long)base.passes);
   } else {
      ok = got.ok && got.seen && (uint32_t)(got.seen_at - got.compare) < 2 * PASS_COUNTS;
      printf("%s %-18s PI DMA cancelled by a PI reset while next: Compare seen at %08x (Compare %08x, %+lld)\n",
             ok ? "ok  " : "FAIL", cpu_engine_names[e], got.seen_at, got.compare,
             got.seen ? (long long)(int32_t)(got.seen_at - got.compare) : 0ll);
   }
   failures += !ok;
}

static void savestate_case(enum cpu_engine e, const char *name, int hook_at, uint32_t value)
{
   struct result saved, loaded;
   int ok;
   cpu_harness_set_hook(save_hook);
   hook_mode = HOOK_SAVE;
   saved = run(e, EVENT_PI, WRITE_RELATIVE, value, 0, hook_at);
   hook_mode = HOOK_LOAD;
   loaded = run(e, EVENT_PI, WRITE_RELATIVE, value, 0, hook_at);
   hook_mode = HOOK_NONE;
   cpu_harness_set_hook(NULL);
   ok = saved.seen && loaded.seen && saved.passes == loaded.passes && saved.at_event == loaded.at_event;
   printf("%s %-18s save %s, then continue vs load: passes %llu/%llu, Count at event %08x/%08x\n",
          ok ? "ok  " : "FAIL", cpu_engine_names[e], name,
          (unsigned long long)saved.passes, (unsigned long long)loaded.passes,
          saved.at_event, loaded.at_event);
   failures += !ok;
}

int main(void)
{
   enum cpu_engine e;
   setvbuf(stdout, NULL, _IONBF, 0);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      pi_case(e, "back by 0x4000", WRITE_RELATIVE, (uint32_t)-0x4000);
      pi_case(e, "to 0 (IPL3)", WRITE_ABSOLUTE, 0);
      pi_case(e, "forward by 0x40", WRITE_RELATIVE, 0x40);
      pi_case(e, "forward by 0x10000", WRITE_RELATIVE, 0x10000);
      pi_case(e, "to 0xFFFFFF00 (wraps after it)", WRITE_ABSOLUTE, 0xFFFFFF00u);
      pi_case(e, "to 0xFFFFFFF0 (wraps before it)", WRITE_ABSOLUTE, 0xFFFFFFF0u);
      pi_case(e, "to 0x90000000", WRITE_ABSOLUTE, 0x90000000u);

      vi_case(e, "back by 0x4000", WRITE_RELATIVE, (uint32_t)-0x4000);
      vi_case(e, "to 0", WRITE_ABSOLUTE, 0);
      vi_case(e, "forward by 0x10000", WRITE_RELATIVE, 0x10000);

      compare_case(e, "no write, Compare = Count + 3000", NO_WRITE, 0, 3000, 0, 1);
      compare_case(e, "Compare behind, Count written 0x2000 below it", WRITE_RELATIVE, (uint32_t)-0x3000, (uint32_t)-0x1000, 0, 1);
      compare_case(e, "Count forward, still before Compare", WRITE_RELATIVE, 0x400, 3000, 0, 1);
      compare_case(e, "Count written past Compare", WRITE_RELATIVE, 4000, 3000, 0, 0);
      compare_case(e, "Count to 0xFFFFF000, Compare 0x800", WRITE_ABSOLUTE, 0xFFFFF000u, 0x800, 1, 1);

      dropped_head_case(e, MOVE_COMPARE_LATER);
      dropped_head_case(e, CANCEL_PI_DMA);

      savestate_case(e, "right after the Count write (back 0x4000)", 1, (uint32_t)-0x4000);
      savestate_case(e, "right before the Count write (back 0x4000)", 0, (uint32_t)-0x4000);
   }
   if (hook_failures)
      printf("FAIL %d savestate calls failed\n", hook_failures);
   return failures || hook_failures ? 1 : 0;
}
