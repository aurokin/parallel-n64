/* Saving a state and loading it resume execution the same way, and neither
 * changes what the program computes (ADR-0019): a store that patches a later
 * word of the page being executed is seen after a save, after a fresh-process
 * style load, and without either. The save and the load are the core's own
 * savestates_save_m64p and savestates_load_m64p; a fresh process has no
 * decoded blocks, so "load" saves, drops them all and loads what it saved.
 * The hook runs inside a store right before the patching store, as the
 * frontend's savestate calls run inside the CPU. */
#include <stdio.h>

#include "support/cpu_harness.h"
#include "main/savestates.h"
#include "r4300/cached_interp.h"
#include "r4300/r4300_core.h"

#define CODE 0x00001000u
#define NEW_INSN 0x34092222u   /* ori t1, zero, 0x2222 */
#define OLD_INSN 0x34091111u   /* ori t1, zero, 0x1111 */

enum resume { NONE, SAVE, LOAD };
static const char *const resume_names[] = { "no save", "save", "fresh load" };
static enum resume mode;

static unsigned char state[24u << 20];
static int hook_failures;

static void resume_hook(void)
{
   size_t size;
   if (mode == NONE)
      return;
   size = savestates_get_m64p_size();
   if (size > sizeof(state) || !savestates_save_m64p(state, sizeof(state))) {
      hook_failures++;
      return;
   }
   if (mode == LOAD) {
      /* A fresh process has no decoded blocks and is parked at some valid
       * PC of its own (dropping the blocks here leaves PC dangling). */
      if (get_r4300_emumode() != 0) {
         free_blocks();
         init_blocks();
         savestates_load_set_pc(UINT32_C(0xa4000040));
      }
      if (!savestates_load_m64p(state, size))
         hook_failures++;
   }
}

int main(void)
{
   struct mips_program p;
   enum cpu_engine e;
   size_t li, target;
   uint32_t address;
   int failures = 0;

   p.count = 0;
   emit(&p, mips_nop());
   li = p.count;
   emit_li(&p, V1, 0);                       /* patched below */
   emit_li(&p, A1, NEW_INSN);
   emit_li(&p, K0, CPU_HARNESS_HOOK);
   emit(&p, mips_sw(R0, 0, K0));             /* save or load point */
   emit(&p, mips_sw(A1, 0, V1));             /* patch six words ahead */
   target = p.count + 6;
   while (p.count < target)
      emit(&p, mips_nop());
   emit(&p, OLD_INSN);
   emit(&p, mips_jr(S7));                     /* leave the page so Count is updated */
   emit(&p, mips_nop());
   while (p.count < 0x400)
      emit(&p, mips_nop());
   emit(&p, mips_mfc0(T2, 9));
   emit_stop(&p);
   address = 0xA0000000u | (CODE + 4 * (uint32_t)target);
   p.words[li] = mips_lui(V1, (uint16_t)(address >> 16));
   p.words[li + 1] = mips_ori(V1, V1, (uint16_t)address);

   setvbuf(stdout, NULL, _IONBF, 0);
   cpu_harness_set_hook(resume_hook);
   for (e = ENGINE_PURE; e <= ENGINE_DYNAREC; ++e) {
      uint64_t count[3];
      for (mode = NONE; mode <= LOAD; ++mode) {
         int stopped, ok;
         uint64_t t1;
         cpu_harness_set_gpr(S7, 0x80000000u | (CODE + 4 * 0x400));
         stopped = cpu_harness_run(e, p.words, p.count, CODE);
         t1 = cpu_harness_gpr(T1);
         count[mode] = cpu_harness_gpr(T2);
         ok = stopped && t1 == 0x2222;
         printf("%s %-18s %-10s t1=0x%llx Count=%llu\n", ok ? "ok  " : "FAIL", cpu_engine_names[e],
                resume_names[mode], (unsigned long long)t1, (unsigned long long)count[mode]);
         failures += !ok;
      }
      /* A saved state reproduces the saving run (ADR-0019). */
      if (count[SAVE] != count[LOAD]) {
         printf("FAIL %-18s Count after save %llu, after load %llu\n", cpu_engine_names[e],
                (unsigned long long)count[SAVE], (unsigned long long)count[LOAD]);
         failures++;
      }
   }
   cpu_harness_set_hook(NULL);
   if (hook_failures)
      printf("FAIL %d savestate calls failed\n", hook_failures);
   return failures || hook_failures ? 1 : 0;
}
