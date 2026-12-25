/* The watchpoint: WatchLo names a physical doubleword and the accesses to it
 * (R, W) that raise a Watch exception instead of happening. BadVAddr is left
 * alone. While EXL is set the access happens, and the exception is taken at
 * the first instruction after EXL is cleared (Accu64 tests 3 to 9, graded on
 * a console). */
#include <stdio.h>

#include "support/cpu_harness.h"

#include "r4300/cp0.h"

#define STATUS   UINT32_C(0x34000000)
#define WORD     UINT32_C(0x00100010)
#define KSEG0    UINT32_C(0x80000000)
#define KSEG1    UINT32_C(0xa0000000)
#define OLD      UINT32_C(0x11223344)
#define NEW      UINT32_C(0x55667788)

#define SYSCALL  UINT32_C(0x0000000c)

enum { WATCH_CODE = 23, BADVADDR_BEFORE = 0x1235 };

static int failures;

static void check(enum cpu_engine engine, const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %s %s: %016llx, want %016llx\n", cpu_engine_names[engine], what,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   }
}

/* Runs `body` with T0 = `vaddr`, T1 = NEW and WatchLo set to `watch`, after an
 * address error that leaves a known BadVAddr. The handler skips that first
 * exception's load and stops at the next one, with Cause in S2 and EPC in S3.
 * Returns the address of the body's first instruction. */
static uint32_t run(enum cpu_engine engine, uint32_t vaddr, uint32_t watch, const uint32_t *body, unsigned count)
{
   const uint32_t data[] = { OLD, OLD, OLD, OLD };
   struct mips_program h = {0}, p = {0};
   unsigned i;
   uint32_t at;

   emit(&h, mips_mfc0(S2, CP0_CAUSE_REG));
   emit(&h, mips_mfc0(S3, CP0_EPC_REG));
   emit(&h, mips_mfc0(S4, CP0_BADVADDR_REG));
   emit(&h, mips_addiu(S1, S1, 1));
   emit(&h, mips_addiu(T3, R0, 1));
   emit(&h, mips_bne(S1, T3, 5));
   emit(&h, mips_nop());
   emit(&h, mips_addiu(T3, S3, 4));
   emit(&h, mips_mtc0(T3, CP0_EPC_REG));
   emit(&h, mips_nop());
   emit(&h, mips_eret());
   emit_stop(&h);
   cpu_harness_load(0x180, h.words, h.count);
   cpu_harness_load(WORD, data, 4);
   cpu_harness_set_gpr(T0, (uint64_t)(int64_t)(int32_t)vaddr);
   cpu_harness_set_gpr(T1, NEW);

   emit(&p, mips_lw(T3, BADVADDR_BEFORE, R0));
   emit_li(&p, T2, watch);
   emit(&p, mips_mtc0(T2, CP0_WATCHLO_REG));
   emit(&p, mips_nop());
   emit(&p, mips_nop());
   at = p.count * 4;
   for (i = 0; i < count; ++i)
      emit(&p, body[i]);
   emit_stop(&p);
   check(engine, "program stopped", cpu_harness_run(engine, p.words, p.count, 0x1000), 1);
   check(engine, "BadVAddr", cpu_harness_gpr(S4), BADVADDR_BEFORE);
   return KSEG0 + 0x1000 + at;
}

static void stops(enum cpu_engine engine, const char *what, uint32_t epc, int in_slot)
{
   check(engine, what, cpu_harness_gpr(S1), 2);
   check(engine, what, cpu_harness_gpr(S2) & (CP0_CAUSE_EXCCODE_MASK | CP0_CAUSE_WATCH_WAITS | CP0_CAUSE_BD),
         (WATCH_CODE << 2) | (in_slot ? CP0_CAUSE_BD : 0));
   check(engine, what, (uint32_t)cpu_harness_gpr(S3), epc);
}

static unsigned frames;

static void on_frame(void)
{
   if (++frames == 3)
      cpu_harness_stop();
}

/* A handler with no branch that touches the watched word each time it runs:
 * the exception waits again whenever EXL is cleared, and leaving the handler
 * is the only place that looks for due events. Frames must still end. */
static void frames_end(enum cpu_engine engine, const char *what, const uint32_t *handler, unsigned count)
{
   struct mips_program p = {0};

   frames = 0;
   cpu_harness_load(0x180, handler, count);
   emit_li(&p, T0, KSEG0 + WORD);
   emit_li(&p, T1, STATUS);
   emit_li(&p, T2, WORD | CP0_WATCHLO_R);
   emit(&p, mips_mtc0(T1, CP0_STATUS_REG));
   emit(&p, mips_mtc0(T2, CP0_WATCHLO_REG));
   emit(&p, mips_nop());
   emit(&p, mips_nop());
   emit(&p, SYSCALL);
   emit(&p, mips_nop());
   cpu_harness_set_frame_hook(on_frame);
   cpu_harness_run(engine, p.words, p.count, 0x1000);
   cpu_harness_set_frame_hook(NULL);
   check(engine, what, frames, 3);
}

int main(void)
{
   const uint32_t leaves_by_eret[] = { mips_lw(S0, 0, T0), mips_eret() };
   const uint32_t leaves_by_mtc0[] = {
      mips_lw(S0, 0, T0), mips_mtc0(T1, CP0_STATUS_REG), mips_nop(), mips_nop(), SYSCALL };
   const uint32_t load[] = { mips_lw(S0, 0, T0) }, store[] = { mips_sw(T1, 0, T0) };
   const uint32_t slot[] = { mips_beq(R0, R0, 1), mips_sw(T1, 0, T0), mips_nop() };
   const uint32_t inside_handler[] = {
      mips_mfc0(T4, CP0_STATUS_REG), mips_ori(T5, T4, CP0_STATUS_EXL), mips_mtc0(T5, CP0_STATUS_REG),
      mips_nop(), mips_nop(), mips_sw(T1, 0, T0), mips_mfc0(S5, CP0_CAUSE_REG), mips_addiu(S6, R0, 1),
      mips_mtc0(T4, CP0_STATUS_REG), mips_addiu(S6, R0, 2) };
   /* The same, but the handler stops watching while the exception waits, and
    * goes through more blocks before it reads Cause. */
   const uint32_t unwatches[] = {
      mips_mfc0(T4, CP0_STATUS_REG), mips_ori(T5, T4, CP0_STATUS_EXL), mips_mtc0(T5, CP0_STATUS_REG),
      mips_nop(), mips_nop(), mips_sw(T1, 0, T0), mips_mtc0(R0, CP0_WATCHLO_REG),
      mips_beq(R0, R0, 1), mips_nop(), mips_beq(R0, R0, 1), mips_nop(),
      mips_mfc0(S5, CP0_CAUSE_REG), mips_addiu(S6, R0, 1),
      mips_mtc0(T4, CP0_STATUS_REG), mips_addiu(S6, R0, 2) };
   /* Three passes over the same blocks, the later ones with WatchLo set. */
   const uint32_t later_blocks[] = {
      mips_beq(R0, R0, 1), mips_nop(), mips_beq(R0, R0, 1), mips_nop(), mips_lw(S0, 0, T0),
      mips_mtc0(T6, CP0_WATCHLO_REG), mips_addiu(S7, S7, 1), mips_bne(S7, T7, -8), mips_nop() };
   enum cpu_engine e;
   uint32_t at;

   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      if (!cpu_engine_names[e])
         continue;
      at = run(e, KSEG0 + WORD + 4, WORD | CP0_WATCHLO_R, load, 1);
      stops(e, "watched LW, cached", at, 0);
      at = run(e, KSEG1 + WORD, WORD | CP0_WATCHLO_R, load, 1);
      stops(e, "watched LW, uncached", at, 0);
      run(e, KSEG0 + WORD, WORD | CP0_WATCHLO_W, load, 1);
      check(e, "LW while stores are watched", cpu_harness_gpr(S1), 1);
      check(e, "LW while stores are watched, value", cpu_harness_gpr(S0), OLD);
      run(e, KSEG0 + WORD + 8, WORD | CP0_WATCHLO_R, load, 1);
      check(e, "LW of the next doubleword", cpu_harness_gpr(S1), 1);

      at = run(e, KSEG0 + WORD, WORD | CP0_WATCHLO_W, store, 1);
      stops(e, "watched SW", at, 0);
      check(e, "watched SW does not happen", cpu_harness_read_word(WORD), OLD);
      run(e, KSEG0 + WORD, WORD | CP0_WATCHLO_R, store, 1);
      check(e, "SW while loads are watched", cpu_harness_read_word(WORD), NEW);
      at = run(e, KSEG0 + WORD, WORD | CP0_WATCHLO_W, slot, 3);
      stops(e, "watched SW in a delay slot", at, 1);

      cpu_harness_set_gpr(T6, WORD | CP0_WATCHLO_R);
      cpu_harness_set_gpr(T7, 3);
      at = run(e, KSEG0 + WORD, 0, later_blocks, 9);
      stops(e, "watched LW, blocks after the MTC0", at + 4 * 4, 0);
      check(e, "watched LW, blocks after the MTC0, passes", cpu_harness_gpr(S7), 1);

      at = run(e, KSEG0 + WORD, WORD | CP0_WATCHLO_W, inside_handler, 10);
      stops(e, "watched SW while EXL is set", at + 9 * 4, 0);
      check(e, "watched SW while EXL is set happens", cpu_harness_read_word(WORD), NEW);
      check(e, "the instruction after the Status write waits", cpu_harness_gpr(S6), 1);
      check(e, "Cause does not show the wait", cpu_harness_gpr(S5) & CP0_CAUSE_WATCH_WAITS, 0);

      at = run(e, KSEG0 + WORD, WORD | CP0_WATCHLO_W, unwatches, 15);
      stops(e, "WatchLo cleared while the exception waits", at + 14 * 4, 0);
      check(e, "WatchLo cleared, the instruction after the Status write", cpu_harness_gpr(S6), 1);
      check(e, "WatchLo cleared, Cause does not show the wait", cpu_harness_gpr(S5) & CP0_CAUSE_WATCH_WAITS, 0);
   }
   cpu_harness_set_fault_recovery(1);
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      if (!cpu_engine_names[e])
         continue;
      frames_end(e, "frames while the exception waits, ERET", leaves_by_eret, 2);
      frames_end(e, "frames while the exception waits, MTC0", leaves_by_mtc0, 5);
   }
   if (!failures)
      printf("ok watchpoint\n");
   return failures != 0;
}
