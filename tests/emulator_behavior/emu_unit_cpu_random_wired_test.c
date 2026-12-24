/* COP0 Random and Wired on the engines, with the flat charge, with half a Count
 * tick an instruction, and with the CPU cost model. The expected values are those n64-systemtest passes on a console
 * (cop0/mod.rs, tlb/mod.rs). */
#include <stdint.h>
#include <stdio.h>

#include "api/m64p_types.h"
#include "main/savestates.h"
#include "r4300/cpu_time_model.h"
#include "r4300/r4300.h"
#include "support/cpu_harness.h"

#define CODE 0x00001000u
#define COP0_RANDOM 1
#define COP0_WIRED 6
#define COP0_COUNT 9

static int failures;

static void check(int ok, const char *engine, const char *what, unsigned got, unsigned expected)
{
   printf("%s %-18s %s: %u, expected %u\n", ok ? "ok  " : "FAIL", engine, what, got, expected);
   failures += !ok;
}

/* From an MTC0 to Wired on, Random after `distance` instructions, the reader
 * included. 31 shows at 2, and the instruction before that still follows the
 * countdown of the Wired before ("Random (decrement)", "Random (read early)"). */
enum between { NOPS, DIVIDES, COUNT_WRITE };

static void test_countdown(enum cpu_engine e)
{
   static const struct { unsigned first, gap, wired, distance; enum between between; uint32_t expected; const char *name; } cases[] = {
      { 0, 4, 0, 3, NOPS, 30, "one step below 31" },
      { 0, 4, 0, 33, NOPS, 0, "the last step to Wired" },
      { 0, 4, 0, 34, NOPS, 31, "round from Wired" },
      { 0, 4, 29, 102, NOPS, 30, "many times round" },
      { 0, 4, 40, 34, NOPS, 63, "below 0 with Wired 40" },
      { 0, 4, 40, 57, NOPS, 40, "Wired 40 itself" },
      { 0, 4, 40, 58, NOPS, 31, "round from Wired 40" },
      { 0, 4, 63, 35, NOPS, 31, "round from Wired 63" },
      { 20, 12, 20, 0, NOPS, 21, "ten steps with Wired 20" },
      { 20, 15, 5, 1, NOPS, 29, "right behind the write, by the old Wired" },
      { 20, 15, 5, 2, NOPS, 31, "one instruction later" },
      { 0, 4, 0, 12, DIVIDES, 21, "whatever an instruction costs" },
      { 0, 4, 0, 12, COUNT_WRITE, 21, "a write to Count does not matter" },
   };
   size_t c;
   unsigned i;

   for (c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c)
   {
      struct mips_program p;
      p.count = 0;
      emit(&p, mips_addiu(T0, R0, (int16_t)cases[c].first));
      emit(&p, mips_addiu(T1, R0, (int16_t)cases[c].wired));
      emit_li(&p, T2, 0x12345678);
      emit(&p, mips_mtc0(T0, COP0_WIRED));
      for (i = 1; i < cases[c].gap; ++i)
         emit(&p, mips_nop());
      if (cases[c].distance)
         emit(&p, mips_mtc0(T1, COP0_WIRED));
      for (i = 1; i < cases[c].distance; ++i)
         emit(&p, cases[c].between == DIVIDES ? mips_r(T2, T2, 0, 0, 0x1A)
                  : cases[c].between == COUNT_WRITE && i == 6 ? mips_mtc0(T2, COP0_COUNT) : mips_nop());
      emit(&p, mips_mfc0(V1, COP0_RANDOM));
      emit_stop(&p);
      if (!cpu_harness_run(e, p.words, p.count, CODE))
         cpu_harness_set_gpr(V1, 99);
      check((uint32_t)cpu_harness_gpr(V1) == cases[c].expected, cpu_engine_names[e], cases[c].name,
            (unsigned)cpu_harness_gpr(V1), cases[c].expected);
   }
}

/* A state holds where the countdown is, up to the write to Wired it was saved
 * right behind: Random goes on from a load as in the run that saved. */
static enum { NOTHING, SAVE, LOAD } hook_does;
static unsigned char state[24u << 20];

static void hook(void)
{
   if (hook_does == SAVE ? !savestates_save_m64p(state, sizeof(state))
         : hook_does == LOAD && !savestates_load_m64p(state, savestates_get_m64p_size()))
   {
      printf("FAIL the state did not %s\n", hook_does == SAVE ? "save" : "load");
      failures++;
   }
}

static void test_savestate(enum cpu_engine e)
{
   static const struct { unsigned distance, after; uint32_t expected; } cases[] = {
      { 1, 1, 31 }, { 1, 2, 30 }, { 2, 1, 30 }, { 9, 5, 19 },
   };
   size_t c;
   unsigned i, how;

   cpu_harness_set_hook(hook);
   for (c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c)
   {
      struct mips_program p;
      size_t branch;
      p.count = 0;
      emit_li(&p, K0, CPU_HARNESS_HOOK);
      emit(&p, mips_addiu(T1, R0, 10));
      branch = emit(&p, 0);
      emit(&p, mips_nop());
      emit(&p, mips_mtc0(T1, COP0_WIRED));
      for (i = 1; i < cases[c].distance; ++i)
         emit(&p, mips_nop());
      p.words[branch] = mips_bne(S6, R0, (int16_t)(p.count - branch - 1));
      emit(&p, mips_sw(R0, 0, K0));
      for (i = 1; i < cases[c].after; ++i)
         emit(&p, mips_nop());
      emit(&p, mips_mfc0(V1, COP0_RANDOM));
      emit_stop(&p);
      for (how = SAVE; how <= LOAD; ++how)
      {
         hook_does = how;
         cpu_harness_set_gpr(S6, how == LOAD);   /* straight to the load */
         if (!cpu_harness_run(e, p.words, p.count, CODE))
            cpu_harness_set_gpr(V1, 99);
         check((uint32_t)cpu_harness_gpr(V1) == cases[c].expected, cpu_engine_names[e],
               how == SAVE ? "after a save" : "after a load", (unsigned)cpu_harness_gpr(V1), cases[c].expected);
      }
   }
   cpu_harness_set_hook(NULL);
   cpu_harness_set_gpr(S6, 0);
}

/* With Wired above 31, MFC0 Random reads span 0..63 (n64-systemtest tlb/mod.rs
 * "Wired OOB/Random": over up to 10,000 reads with a varying gap it must see
 * a value below 10 and one above 54). The program reads Random 256 times
 * with a gap that grows by one NOP-loop iteration each time and keeps the
 * minimum and maximum. Wired below 32 keeps Random in [Wired, 31]. */
static void program(struct mips_program *p, uint32_t wired)
{
   size_t loop, spin;
   p->count = 0;
   emit(p, mips_nop());
   emit_li(p, T0, wired);
   emit(p, mips_mtc0(T0, 6));                  /* Wired */
   emit_li(p, S0, 100);                        /* min */
   emit(p, mips_or(S1, R0, R0));               /* max */
   emit_li(p, S2, 256);                        /* reads */
   emit(p, mips_or(S3, R0, R0));               /* gap */
   loop = emit(p, mips_mfc0(T1, 1));           /* Random */
   emit(p, mips_r(T1, S0, T2, 0, 0x2B));       /* sltu t2, t1, s0 */
   emit(p, mips_beq(T2, R0, 2));
   emit(p, mips_nop());
   emit(p, mips_or(S0, T1, R0));
   emit(p, mips_r(S1, T1, T2, 0, 0x2B));       /* sltu t2, s1, t1 */
   emit(p, mips_beq(T2, R0, 2));
   emit(p, mips_nop());
   emit(p, mips_or(S1, T1, R0));
   emit(p, mips_addiu(S3, S3, 1));
   emit(p, mips_or(T3, S3, R0));
   spin = emit(p, mips_addiu(T3, T3, -1));
   emit(p, mips_bne(T3, R0, (int16_t)(spin - p->count - 1)));
   emit(p, mips_nop());
   emit(p, mips_addiu(S2, S2, -1));
   emit(p, mips_bne(S2, R0, (int16_t)(loop - p->count - 1)));
   emit(p, mips_nop());
   emit_stop(p);
}

static void test_range(enum cpu_engine e)
{
   static const uint32_t wired_values[] = { 32, 60, 63, 96, 0, 10, 31 };
   struct mips_program p;
   size_t i;

   for (i = 0; i < sizeof(wired_values) / sizeof(wired_values[0]); ++i) {
      const uint32_t w = wired_values[i] & 63;
      uint64_t lo, hi;
      int ok;
      program(&p, wired_values[i]);
      if (!cpu_harness_run(e, p.words, p.count, CODE)) {
         printf("FAIL %s: did not stop\n", cpu_engine_names[e]);
         failures++;
         continue;
      }
      lo = cpu_harness_gpr(S0);
      hi = cpu_harness_gpr(S1);
      ok = w >= 32 ? (lo < 10 && hi > 54 && hi <= 63) : (lo >= w && hi <= 31);
      printf("%s %-18s Wired %u: Random seen in [%llu..%llu]\n", ok ? "ok  " : "FAIL",
             cpu_engine_names[e], wired_values[i], (unsigned long long)lo, (unsigned long long)hi);
      failures += !ok;
   }
}

int main(void)
{
   char error[160];
   enum cpu_engine e;

   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      test_countdown(e);
      test_savestate(e);
      test_range(e);
   }
   puts("with half a Count tick an instruction:");
   count_per_op = 1;
   count_shift = 1;
   for (e = ENGINE_PURE; e <= ENGINE_CACHED; ++e)
   {
      test_countdown(e);
      test_savestate(e);
   }
   count_per_op = COUNT_PER_OP_DEFAULT;
   count_shift = 0;
   /* The model charges the pure interpreter and the block JIT, which the
    * .block_jit variant puts in its place. */
   if (!cpu_time_configure("1", error, sizeof(error)))
      failures++;
   puts("with the CPU cost model:");
   test_countdown(ENGINE_PURE);
   test_savestate(ENGINE_PURE);
   return failures ? 1 : 0;
}
