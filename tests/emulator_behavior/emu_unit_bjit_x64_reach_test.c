/* The x86-64 block JIT addresses the core's state as 32-bit displacements
 * from one base register (bjit_x64.cpp, kBaseReg). Its mapped-entry guard
 * folds the page index into the displacement of tlb_lut_r, so
 * bjit_backend_init must refuse a table whose last entry is out of reach
 * even when its first entry is in reach, instead of emitting displacements
 * that wrap. Init only computes displacements and builds the entry
 * trampoline; nothing here is dereferenced. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "r4300/bjit/bjit_emit.h"

static int64_t state[256];

/* An environment whose every pointer is in `state`, except tlb_lut_r at
 * `offset` bytes from the base address (&reg[16]). */
static int init_with_table(uintptr_t offset)
{
   struct bjit_env env;
   void *const inside = &state[128];
   unsigned i;
   memset(&env, 0, sizeof(env));
   env.reg = state;
   env.hi = inside; env.lo = inside; env.pc = inside; env.delay_slot = inside;
   env.cached_load = inside;
   env.rdram = inside; env.code_page = inside; env.cp0_status = inside; env.cp0_regs = inside;
   env.fpr_simple = inside; env.fpr_double = inside; env.fpr_full = inside; env.fpr_fs_simple = inside;
   env.fpu_result = inside; env.fcr31 = inside;
   for (i = 0; i < 4; ++i)
   {
      env.readmem[i] = inside;
      env.writemem[i] = inside;
   }
   env.tlb_lut_w = inside;
   env.rdram_store_handler = inside;
   env.tlb_lut_r = (uint32_t *)((uintptr_t)&state[16] + offset);
   env.count = inside; env.last_addr = inside; env.next_interrupt = inside; env.skip_jump = inside;
   env.count_per_op = inside;
   env.count_rest = inside;
   env.source_changed = inside;
   env.cost_state = inside; env.cost_instructions = inside; env.mapping_generation = inside;
   if (!bjit_backend_init(&env))
      return 0;
   bjit_backend_shutdown();
   return 1;
}

int main(void)
{
   /* 1 << 20 entries of 4 bytes: the last entry is 0x3FFFFC past the first. */
   static const struct { uintptr_t offset; int accepted; const char *what; } cases[] = {
      { 0x1000u, 1, "the whole table inside the base" },
      { 0x7FC00000u, 1, "the last entry at the end of reach" },
      { 0x7FC00004u, 0, "the last entry one word out of reach" },
      { 0x7FF00000u, 0, "only the first entry in reach" },
   };
   unsigned i;
   int failed = 0;
   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
   {
      const int accepted = init_with_table(cases[i].offset);
      if (accepted != cases[i].accepted)
      {
         printf("FAIL: %s: init %s\n", cases[i].what, accepted ? "accepted it" : "refused it");
         failed = 1;
      }
   }
   if (!failed)
      printf("ok\n");
   return failed;
}
