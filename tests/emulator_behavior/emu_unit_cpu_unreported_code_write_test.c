/* Code rewritten in RDRAM by something that does not report the write (as
 * RSP microcode or the renderer may) must still run as the new words, as it
 * does on the pure interpreter, which refetches every instruction. The block
 * JIT finds such writes only with its source check on (bjit_config.verify,
 * the default), and must find them on every entry of a block: from its
 * dispatcher, and from another block, or itself, jumping straight to it.
 * The rewrite is made by the harness hook, inside a store of the running
 * program, straight into RDRAM.
 *
 * The cached interpreter and the dynamic recompiler do not check their
 * code against memory, so they are not run here. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "r4300/cp0.h"

#define CODE    0x00001000u   /* physical address of the main program */
#define ROUTINE 0x00002000u   /* physical address of the called routine */

static int failures;

/* What the hook writes, where, and on which of its calls (1 = the first). */
static uint32_t patch_address, patch_word;
static unsigned patch_on, hook_calls;

static void patch_hook(void)
{
   if (++hook_calls == patch_on)
      cpu_harness_write_word(patch_address, patch_word);
}

static void expect_v0(enum cpu_engine e, const char *name, const struct mips_program *p, uint64_t want)
{
   uint64_t got;
   hook_calls = 0;
   if (!cpu_harness_run(e, p->words, p->count, CODE)) {
      printf("FAIL %-18s %s: did not stop\n", cpu_engine_names[e], name);
      failures++;
      return;
   }
   got = cpu_harness_gpr(V0);
   if (got != want) {
      printf("FAIL %-18s %s: v0=%llu want %llu\n", cpu_engine_names[e], name,
             (unsigned long long)got, (unsigned long long)want);
      failures++;
   } else
      printf("ok   %-18s %s\n", cpu_engine_names[e], name);
}

/* Calls the routine three times, has the hook replace its word `index`
 * with `addiu v0, v0, add`, and calls it twice more. The routine adds 1, 2,
 * 4 and 8 (the last in the delay slot of its return), so v0 ends as
 * 3 * 15 + 2 * (15 - old + add). Its five words are compared as two
 * doublewords and a word, and the index picks the low half, the high half
 * or the odd word. */
static uint64_t patched_routine(struct mips_program *p, unsigned index, int16_t add)
{
   static const int16_t adds[5] = { 1, 2, 4, 0, 8 };
   const uint32_t routine[5] = {
      mips_addiu(V0, V0, adds[0]), mips_addiu(V0, V0, adds[1]), mips_addiu(V0, V0, adds[2]),
      mips_jr(RA), mips_addiu(V0, V0, adds[4]) };
   size_t loop;

   cpu_harness_load(ROUTINE, routine, 5);
   patch_address = ROUTINE + 4 * index;
   patch_word = mips_addiu(V0, V0, add);
   patch_on = 1;

   p->count = 0;
   emit(p, mips_lui(K0, CPU_HARNESS_HOOK >> 16));
   emit(p, mips_addiu(V0, R0, 0));
   emit(p, mips_addiu(S0, R0, 3));
   loop = emit(p, mips_jal(0x80000000u | ROUTINE));
   emit(p, mips_nop());
   emit(p, mips_addiu(S0, S0, -1));
   emit(p, mips_bne(S0, R0, (int16_t)(loop - (p->count + 1))));
   emit(p, mips_nop());
   emit(p, mips_sw(R0, 0, K0));
   emit(p, mips_addiu(S0, R0, 2));
   loop = emit(p, mips_jal(0x80000000u | ROUTINE));
   emit(p, mips_nop());
   emit(p, mips_addiu(S0, S0, -1));
   emit(p, mips_bne(S0, R0, (int16_t)(loop - (p->count + 1))));
   emit(p, mips_nop());
   emit_stop(p);
   return 3 * 15 + 2 * (uint64_t)(15 - adds[index] + add);
}

/* A loop whose body has the hook replace the body's first word on its
 * second call: two passes add 1, the next two the new value. */
static uint64_t patched_loop(struct mips_program *p, int16_t add, int mapped)
{
   size_t loop;
   p->count = 0;
   emit(p, mips_lui(K0, CPU_HARNESS_HOOK >> 16));
   emit(p, mips_addiu(V0, R0, 0));
   if (mapped)
   {
      /* Same loop through a stable read LUT slot. An unchanged mapping
       * cannot substitute for checking the words on a chained entry. */
      emit_li(p, T0, 0x00400000);
      emit(p, mips_mtc0(T0, CP0_ENTRYHI_REG));
      emit_li(p, T1, ((CODE >> 12) << 6) | 7);
      emit(p, mips_mtc0(T1, CP0_ENTRYLO0_REG));
      emit(p, mips_mtc0(T1, CP0_ENTRYLO1_REG));
      emit(p, mips_mtc0(R0, CP0_PAGEMASK_REG));
      emit(p, mips_mtc0(R0, CP0_INDEX_REG));
      emit(p, mips_tlbwi());
      emit(p, mips_addiu(T0, T0, (int16_t)(4 * (p->count + 3))));
      emit(p, mips_jr(T0));
      emit(p, mips_nop());
   }
   emit(p, mips_addiu(S0, R0, 4));
   loop = emit(p, mips_addiu(V0, V0, 1));
   emit(p, mips_sw(R0, 0, K0));
   emit(p, mips_addiu(S0, S0, -1));
   emit(p, mips_bne(S0, R0, (int16_t)(loop - (p->count + 1))));
   emit(p, mips_nop());
   emit_stop(p);
   patch_address = CODE + 4 * (uint32_t)loop;
   patch_word = mips_addiu(V0, V0, add);
   patch_on = 2;
   return 2 + 2 * (uint64_t)add;
}

int main(void)
{
   static const enum cpu_engine engines[] = { ENGINE_PURE, ENGINE_BLOCK_JIT };
   struct mips_program p;
   unsigned i;

   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_hook(patch_hook);
   for (i = 0; i < sizeof(engines) / sizeof(engines[0]); ++i) {
      const enum cpu_engine e = engines[i];
      uint64_t want;
      want = patched_routine(&p, 0, 0x100);
      expect_v0(e, "routine's first word rewritten between calls", &p, want);
      want = patched_routine(&p, 1, 0x200);
      expect_v0(e, "routine's second word rewritten between calls", &p, want);
      want = patched_routine(&p, 4, 0x400);
      expect_v0(e, "routine's delay slot rewritten between calls", &p, want);
      want = patched_loop(&p, 0x100, 0);
      expect_v0(e, "loop body rewritten while it runs", &p, want);
      want = patched_loop(&p, 0x100, 1);
      expect_v0(e, "mapped loop rewritten while it runs", &p, want);
   }
   return failures ? 1 : 0;
}
